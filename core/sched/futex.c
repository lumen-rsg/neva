#include "sched_internal.h"
#include "arch_cpu.h"
#include "physical_access.h"
#include "mmu.h"
#include "neva_abi.h"
#include "pmm.h"
#include "timekeeping.h"
#include "vm_fault.h"

#define FUTEX_HASH_BITS    8U
#define FUTEX_HASH_BUCKETS (1U << FUTEX_HASH_BITS)

typedef struct FutexBucket {
    NevaThread* head;
    NevaThread* tail;
} FutexBucket;

static FutexBucket g_futex_buckets[FUTEX_HASH_BUCKETS];

static FutexBucket* futex_bucket_for(void* key_space, uintptr_t key_addr) {
    uint64_t h = (uint64_t)(uintptr_t)key_space ^ ((uint64_t)key_addr >> 2);
    h *= 0x9E3779B97F4A7C15ULL;
    return &g_futex_buckets[(size_t)(h >> (64U - FUTEX_HASH_BITS))];
}

static void futex_enqueue_locked(NevaThread* thread, void* key_space,
                                 uintptr_t key_addr) {
    FutexBucket* bucket = futex_bucket_for(key_space, key_addr);
    thread->wait.source = bucket;
    thread->wait.futex_key_space = key_space;
    thread->wait.futex_key_addr = key_addr;
    thread->wait.queue_previous = bucket->tail;
    thread->wait.queue_next = NULL;
    if (bucket->tail) bucket->tail->wait.queue_next = thread;
    else bucket->head = thread;
    bucket->tail = thread;
}

void sched_futex_unlink_locked(NevaThread* thread) {
    if (!thread) return;
    FutexBucket* bucket = (FutexBucket*)thread->wait.source;
    if (!bucket) return;
    NevaThread* prev = thread->wait.queue_previous;
    NevaThread* next = thread->wait.queue_next;
    if (prev) prev->wait.queue_next = next;
    else if (bucket->head == thread) bucket->head = next;
    if (next) next->wait.queue_previous = prev;
    else if (bucket->tail == thread) bucket->tail = prev;
    thread->wait.queue_previous = NULL;
    thread->wait.queue_next = NULL;
    thread->wait.source = NULL;
}

static NevaStatus futex_pin_user_word(AddressSpace* as, uintptr_t uaddr,
                                      int write_access,
                                      uintptr_t* out_paddr) {
    if (!as || !out_paddr || (uaddr & 3U) != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uintptr_t paddr = 0;
    int rc = mmu_translate_and_pin_user_ram(as, uaddr, write_access, &paddr);
    if (rc == -2) return NEVA_STATUS_INVALID_ARGUMENT;
    if (rc < 0) {
        NevaStatus prep = vm_user_range_prepare(
            as, uaddr, sizeof(uint32_t), write_access);
        if (prep != NEVA_STATUS_OK) return prep;
        rc = mmu_translate_and_pin_user_ram(as, uaddr, write_access, &paddr);
        if (rc == -2) return NEVA_STATUS_INVALID_ARGUMENT;
        if (rc < 0) return NEVA_STATUS_FAULT;
    }
    *out_paddr = paddr;
    return NEVA_STATUS_OK;
}

static void futex_unpin_word(uintptr_t paddr) {
    if (paddr != 0) {
        (void)pmm_frame_unpin(paddr & ~((uintptr_t)MMU_PAGE_SIZE - 1));
    }
}

static NevaStatus futex_resolve_key(AddressSpace* as, uintptr_t uaddr,
                                    uint32_t op, void** key_space_out,
                                    uintptr_t* key_addr_out) {
    uintptr_t paddr = 0;
    NevaStatus status = futex_pin_user_word(as, uaddr, 0, &paddr);
    if (status != NEVA_STATUS_OK) return status;
    futex_unpin_word(paddr);
    if ((op & NEVA_FUTEX_PRIVATE) != 0) {
        *key_space_out = as;
        *key_addr_out = uaddr;
    } else {
        *key_space_out = NULL;
        *key_addr_out = paddr;
    }
    return NEVA_STATUS_OK;
}

NevaStatus scheduler_futex_wait(NevaThread* thread, uintptr_t uaddr, uint32_t op,
                                uint32_t expected, uint64_t deadline_ns,
                                TrapFrame* frame, int* blocked_out) {
    if (blocked_out) *blocked_out = 0;
    if (!thread || !thread->address_space || !frame || !blocked_out) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if ((op & ~NEVA_FUTEX_FLAGS_MASK) != 0U) return NEVA_STATUS_NOT_SUPPORTED;

    AddressSpace* as = thread->address_space;
    uintptr_t paddr = 0;
    NevaStatus status = futex_pin_user_word(as, uaddr, 0, &paddr);
    if (status != NEVA_STATUS_OK) return status;

    void* key_space = ((op & NEVA_FUTEX_PRIVATE) != 0) ? (void*)as : NULL;
    uintptr_t key_addr = ((op & NEVA_FUTEX_PRIVATE) != 0) ? uaddr : paddr;

    int wake_cpu = -1;
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    const uint32_t* kptr = (const uint32_t*)physical_to_kernel(paddr);
    uint32_t current_val = __atomic_load_n(kptr, __ATOMIC_ACQUIRE);
    if (current_val != expected) {
        status = NEVA_STATUS_WOULD_BLOCK;
    } else if (thread->state >= THREAD_DYING) {
        status = NEVA_STATUS_CANCELLED;
    } else if (sched_deliverable_signal_locked(thread)) {
        status = NEVA_STATUS_INTERRUPTED;
    } else if (deadline_ns != NEVA_DEADLINE_INFINITE
               && timekeeping_monotonic_ns() >= deadline_ns) {
        status = NEVA_STATUS_TIMED_OUT;
    } else if (thread->wait.reason != BLOCK_REASON_NONE) {
        status = NEVA_STATUS_BUSY;
    } else {
        thread->wait.reason = BLOCK_REASON_FUTEX;
        thread->wait.deadline_ns = deadline_ns;
        futex_enqueue_locked(thread, key_space, key_addr);
        sched_deadline_enqueue_locked(thread);
        if (thread == g_sched_deadline_head) {
            wake_cpu = sched_timer_wake_target_locked(deadline_ns);
        }
        sched_mark_blocked_locked(thread);
        *blocked_out = 1;
        status = NEVA_STATUS_OK;
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    futex_unpin_word(paddr);
    sched_wake_idle_cpu_if_needed(wake_cpu);
    return status;
}

static uint32_t futex_wake_key_locked(void* key_space, uintptr_t key_addr,
                                      uint32_t max_wake) {
    if (max_wake == 0) return 0;
    FutexBucket* bucket = futex_bucket_for(key_space, key_addr);
    uint32_t woken = 0;
    NevaThread* t = bucket->head;
    while (t && woken < max_wake) {
        NevaThread* next = t->wait.queue_next;
        if (t->state == THREAD_BLOCKED
            && t->wait.reason == BLOCK_REASON_FUTEX
            && t->wait.futex_key_space == key_space
            && t->wait.futex_key_addr == key_addr) {
            (void)sched_wait_cancel_locked(t, NEVA_STATUS_OK, 1);
            woken++;
        }
        t = next;
    }
    return woken;
}

int64_t scheduler_futex_wake(NevaThread* thread, uintptr_t uaddr, uint32_t op,
                             uint32_t max_wake) {
    if (!thread || !thread->address_space) return NEVA_STATUS_INVALID_ARGUMENT;
    if ((op & ~NEVA_FUTEX_FLAGS_MASK) != 0U) return NEVA_STATUS_NOT_SUPPORTED;
    void* key_space = NULL;
    uintptr_t key_addr = 0;
    NevaStatus status = futex_resolve_key(
        thread->address_space, uaddr, op, &key_space, &key_addr);
    if (status != NEVA_STATUS_OK) return status;

    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    uint32_t woken = futex_wake_key_locked(key_space, key_addr, max_wake);
    uint32_t wake_mask = (woken > 0) ? sched_pick_idle_cpus_locked(woken) : 0U;
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    if (woken > 0) {
        arch_cpu_send_event();
        sched_wake_idle_cpus_if_needed(wake_mask);
    }
    return (int64_t)woken;
}

static uint32_t futex_requeue_key_locked(void* key_space, uintptr_t key_addr,
                                         void* key_space2, uintptr_t key_addr2,
                                         uint32_t max_requeue) {
    if (max_requeue == 0
        || (key_space == key_space2 && key_addr == key_addr2)) {
        return 0;
    }
    FutexBucket* src_bucket = futex_bucket_for(key_space, key_addr);
    uint32_t requeued = 0;
    NevaThread* t = src_bucket->head;
    while (t && requeued < max_requeue) {
        NevaThread* next = t->wait.queue_next;
        if (t->state == THREAD_BLOCKED
            && t->wait.reason == BLOCK_REASON_FUTEX
            && t->wait.futex_key_space == key_space
            && t->wait.futex_key_addr == key_addr) {
            sched_futex_unlink_locked(t);
            futex_enqueue_locked(t, key_space2, key_addr2);
            requeued++;
        }
        t = next;
    }
    return requeued;
}

int64_t scheduler_futex_requeue(NevaThread* thread, uintptr_t uaddr,
                                uint32_t op, uint32_t max_wake,
                                uint32_t max_requeue, uintptr_t uaddr2) {
    if (!thread || !thread->address_space) return NEVA_STATUS_INVALID_ARGUMENT;
    if ((op & ~NEVA_FUTEX_FLAGS_MASK) != 0U) return NEVA_STATUS_NOT_SUPPORTED;
    void* key_space = NULL;
    uintptr_t key_addr = 0;
    NevaStatus status = futex_resolve_key(
        thread->address_space, uaddr, op, &key_space, &key_addr);
    if (status != NEVA_STATUS_OK) return status;

    void* key_space2 = NULL;
    uintptr_t key_addr2 = 0;
    status = futex_resolve_key(
        thread->address_space, uaddr2, op, &key_space2, &key_addr2);
    if (status != NEVA_STATUS_OK) return status;

    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    uint32_t woken = futex_wake_key_locked(key_space, key_addr, max_wake);
    uint32_t requeued = futex_requeue_key_locked(
        key_space, key_addr, key_space2, key_addr2, max_requeue);
    uint32_t wake_mask = (woken > 0) ? sched_pick_idle_cpus_locked(woken) : 0U;
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    if (woken > 0) {
        arch_cpu_send_event();
        sched_wake_idle_cpus_if_needed(wake_mask);
    }
    return (int64_t)(woken + requeued);
}

int64_t scheduler_futex_cmp_requeue(NevaThread* thread, uintptr_t uaddr,
                                    uint32_t op, uint32_t max_wake,
                                    uint32_t max_requeue, uintptr_t uaddr2,
                                    uint32_t expected) {
    if (!thread || !thread->address_space) return NEVA_STATUS_INVALID_ARGUMENT;
    if ((op & ~NEVA_FUTEX_FLAGS_MASK) != 0U) return NEVA_STATUS_NOT_SUPPORTED;

    AddressSpace* as = thread->address_space;
    uintptr_t paddr1 = 0;
    NevaStatus status = futex_pin_user_word(as, uaddr, 0, &paddr1);
    if (status != NEVA_STATUS_OK) return status;

    void* key_space2 = NULL;
    uintptr_t key_addr2 = 0;
    status = futex_resolve_key(as, uaddr2, op, &key_space2, &key_addr2);
    if (status != NEVA_STATUS_OK) {
        futex_unpin_word(paddr1);
        return status;
    }

    void* key_space = ((op & NEVA_FUTEX_PRIVATE) != 0U) ? (void*)as : NULL;
    uintptr_t key_addr = ((op & NEVA_FUTEX_PRIVATE) != 0U) ? uaddr : paddr1;

    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    const uint32_t* kptr = (const uint32_t*)physical_to_kernel(paddr1);
    uint32_t current_val = __atomic_load_n(kptr, __ATOMIC_ACQUIRE);
    if (current_val != expected) {
        spinlock_release(&g_sched_lock);
        spinlock_irq_restore(flags);
        futex_unpin_word(paddr1);
        return NEVA_STATUS_WOULD_BLOCK;
    }
    uint32_t woken = futex_wake_key_locked(key_space, key_addr, max_wake);
    uint32_t requeued = futex_requeue_key_locked(
        key_space, key_addr, key_space2, key_addr2, max_requeue);
    uint32_t wake_mask = (woken > 0) ? sched_pick_idle_cpus_locked(woken) : 0U;
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    futex_unpin_word(paddr1);
    if (woken > 0) {
        arch_cpu_send_event();
        sched_wake_idle_cpus_if_needed(wake_mask);
    }
    return (int64_t)(woken + requeued);
}

void scheduler_futex_wake_private(AddressSpace* as, uintptr_t uaddr,
                                  uint32_t max_wake) {
    if (!as || (uaddr & 3U) != 0) return;
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    uint32_t woken = futex_wake_key_locked(as, uaddr, max_wake);
    uint32_t wake_mask = (woken > 0) ? sched_pick_idle_cpus_locked(woken) : 0U;
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    if (woken > 0) {
        arch_cpu_send_event();
        sched_wake_idle_cpus_if_needed(wake_mask);
    }
}

void scheduler_futex_clear_and_wake(NevaThread* thread, uintptr_t uaddr) {
    if (!thread || !thread->address_space || (uaddr & 3U) != 0) return;
    AddressSpace* as = thread->address_space;
    uintptr_t paddr = 0;
    if (futex_pin_user_word(as, uaddr, 1, &paddr) != NEVA_STATUS_OK) return;

    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    uint32_t* kptr = (uint32_t*)physical_to_kernel(paddr);
    __atomic_store_n(kptr, 0U, __ATOMIC_RELEASE);
    uint32_t woken = futex_wake_key_locked(NULL, paddr, 1);
    if (woken == 0) {
        woken = futex_wake_key_locked(as, uaddr, 1);
    }
    uint32_t wake_mask = (woken > 0) ? sched_pick_idle_cpus_locked(woken) : 0U;
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    futex_unpin_word(paddr);
    if (woken > 0) {
        arch_cpu_send_event();
        sched_wake_idle_cpus_if_needed(wake_mask);
    }
}
