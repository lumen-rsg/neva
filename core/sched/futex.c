#include "sched_internal.h"
#include "arch_cpu.h"
#include "physical_access.h"
#include "mmu.h"
#include "neva_abi.h"
#include "pmm.h"
#include "timekeeping.h"
#include "vm_fault.h"

#define FUTEX_HASH_BITS    6U
#define FUTEX_HASH_BUCKETS (1U << FUTEX_HASH_BITS)

// Each bucket occupies its own 64-byte cache line (NV-H02 / NV-C01), enabling
// independent lock-free-of-g_sched_lock futex operations across CPUs.
typedef struct FutexBucket {
    _Alignas(64) SpinLock lock;
    NevaThread* head;
    NevaThread* tail;
} FutexBucket;

_Static_assert(sizeof(FutexBucket) == 64U, "FutexBucket must occupy one cacheline");

static FutexBucket g_futex_buckets[FUTEX_HASH_BUCKETS];

static inline size_t futex_bucket_index(void* key_space, uintptr_t key_addr) {
    uint64_t h = (uint64_t)(uintptr_t)key_space ^ ((uint64_t)key_addr >> 2);
    h *= 0x9E3779B97F4A7C15ULL;
    return (size_t)(h >> (64U - FUTEX_HASH_BITS));
}

static uint64_t futex_lock_two_buckets(size_t idx1, size_t idx2) {
    if (idx1 == idx2) {
        return spinlock_acquire_irqsave(&g_futex_buckets[idx1].lock);
    }
    if (idx1 < idx2) {
        uint64_t flags = spinlock_acquire_irqsave(&g_futex_buckets[idx1].lock);
        spinlock_acquire(&g_futex_buckets[idx2].lock);
        return flags;
    }
    uint64_t flags = spinlock_acquire_irqsave(&g_futex_buckets[idx2].lock);
    spinlock_acquire(&g_futex_buckets[idx1].lock);
    return flags;
}

static void futex_unlock_two_buckets(size_t idx1, size_t idx2, uint64_t flags) {
    if (idx1 == idx2) {
        spinlock_release(&g_futex_buckets[idx1].lock);
    } else if (idx1 < idx2) {
        spinlock_release(&g_futex_buckets[idx2].lock);
        spinlock_release(&g_futex_buckets[idx1].lock);
    } else {
        spinlock_release(&g_futex_buckets[idx1].lock);
        spinlock_release(&g_futex_buckets[idx2].lock);
    }
    spinlock_irq_restore(flags);
}

// Caller holds bucket->lock (Level 2) and thread->state_lock (Level 3).
static void futex_enqueue_bucket_locked(FutexBucket* bucket, NevaThread* thread,
                                        void* key_space, uintptr_t key_addr) {
    thread->wait.source = bucket;
    thread->wait.futex_key_space = key_space;
    thread->wait.futex_key_addr = key_addr;
    thread->wait.queue_previous = bucket->tail;
    thread->wait.queue_next = NULL;
    if (bucket->tail) bucket->tail->wait.queue_next = thread;
    else bucket->head = thread;
    bucket->tail = thread;
}

// Caller holds bucket->lock (Level 2) and thread->state_lock (Level 3).
void sched_futex_unlink_bucket_locked(NevaThread* thread) {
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

// Cancel a single futex waiter cleanly under Level 2 (bucket->lock) -> Level 3
// (thread->state_lock). Handles concurrent FUTEX_REQUEUE across buckets.
// Returns 1 if woken and made runnable, 0 if not woken / already gone.
int sched_futex_cancel_waiter(NevaThread* thread, NevaStatus status,
                              int make_runnable,
                              uint64_t expected_deadline_ns) {
    if (!thread) return 0;

    for (;;) {
        uint64_t flags = spinlock_acquire_irqsave(&thread->state_lock);
        if (thread->wait.reason != BLOCK_REASON_FUTEX
            || (expected_deadline_ns != NEVA_DEADLINE_INFINITE
                && (thread->wait.deadline_ns != expected_deadline_ns
                    || __atomic_load_n(&thread->wait.deadline_heap_slot,
                                       __ATOMIC_ACQUIRE) != 0U))) {
            spinlock_release(&thread->state_lock);
            spinlock_irq_restore(flags);
            return 0;
        }
        FutexBucket* bucket = (FutexBucket*)thread->wait.source;
        spinlock_release(&thread->state_lock);
        spinlock_irq_restore(flags);
        if (!bucket) return 0;

        flags = spinlock_acquire_irqsave(&bucket->lock);
        spinlock_acquire(&thread->state_lock);
        if (thread->wait.reason != BLOCK_REASON_FUTEX
            || (expected_deadline_ns != NEVA_DEADLINE_INFINITE
                && (thread->wait.deadline_ns != expected_deadline_ns
                    || __atomic_load_n(&thread->wait.deadline_heap_slot,
                                       __ATOMIC_ACQUIRE) != 0U))) {
            spinlock_release(&thread->state_lock);
            spinlock_release(&bucket->lock);
            spinlock_irq_restore(flags);
            return 0;
        }
        if ((FutexBucket*)thread->wait.source != bucket) {
            // Requeued to another bucket concurrently; retry with new bucket.
            spinlock_release(&thread->state_lock);
            spinlock_release(&bucket->lock);
            spinlock_irq_restore(flags);
            continue;
        }

        sched_futex_unlink_bucket_locked(thread);
        sched_deadline_unlink_state_locked(thread);
        if (thread->kernel_sp) {
            ((TrapFrame*)thread->kernel_sp)->x[0] = (uint64_t)(int64_t)status;
        }
        sched_wait_reset_state_locked(thread);
        int woke = 0;
        if (make_runnable) {
            uint64_t now_ns = (thread->priority == THREAD_PRIORITY_LOW)
                ? timekeeping_monotonic_ns() : 0ULL;
            sched_make_runnable_state_locked(thread, now_ns);
            if (thread->state == THREAD_READY) woke = 1;
        }
        spinlock_release(&thread->state_lock);
        spinlock_release(&bucket->lock);
        spinlock_irq_restore(flags);
        return woke;
    }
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
    FutexBucket* bucket = &g_futex_buckets[futex_bucket_index(key_space, key_addr)];

    uint64_t flags = spinlock_acquire_irqsave(&bucket->lock);
    spinlock_acquire(&thread->state_lock);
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
        futex_enqueue_bucket_locked(bucket, thread, key_space, key_addr);
        sched_deadline_enqueue_state_locked(thread);
        sched_mark_blocked_state_locked(thread);
        *blocked_out = 1;
        status = NEVA_STATUS_OK;
    }
    spinlock_release(&thread->state_lock);
    spinlock_release(&bucket->lock);
    spinlock_irq_restore(flags);
    futex_unpin_word(paddr);
    return status;
}

// Caller holds bucket->lock (Level 2).
static uint32_t futex_wake_bucket_locked(FutexBucket* bucket,
                                         void* key_space, uintptr_t key_addr,
                                         uint32_t max_wake) {
    if (max_wake == 0U || !bucket->head) return 0U;
    uint32_t woken = 0U;
    uint64_t now_ns = 0ULL;
    NevaThread* t = bucket->head;
    while (t && woken < max_wake) {
        NevaThread* next = t->wait.queue_next;
        spinlock_acquire(&t->state_lock);
        if (t->state == THREAD_BLOCKED
            && t->wait.reason == BLOCK_REASON_FUTEX
            && t->wait.futex_key_space == key_space
            && t->wait.futex_key_addr == key_addr) {
            sched_futex_unlink_bucket_locked(t);
            sched_deadline_unlink_state_locked(t);
            if (t->kernel_sp) {
                ((TrapFrame*)t->kernel_sp)->x[0] = (uint64_t)(int64_t)NEVA_STATUS_OK;
            }
            sched_wait_reset_state_locked(t);
            if (now_ns == 0ULL && t->priority == THREAD_PRIORITY_LOW) {
                now_ns = timekeeping_monotonic_ns();
            }
            sched_make_runnable_state_locked(t, now_ns);
            woken++;
        }
        spinlock_release(&t->state_lock);
        t = next;
    }
    return woken;
}

int64_t scheduler_futex_wake(NevaThread* thread, uintptr_t uaddr, uint32_t op,
                             uint32_t max_wake) {
    if (!thread || !thread->address_space) return NEVA_STATUS_INVALID_ARGUMENT;
    if ((op & ~NEVA_FUTEX_FLAGS_MASK) != 0U) return NEVA_STATUS_NOT_SUPPORTED;
    if ((uaddr & 3U) != 0U) return NEVA_STATUS_INVALID_ARGUMENT;

    // NV-M12 fast path for FUTEX_PRIVATE: hash (as, uaddr) directly under the
    // single bucket lock, skipping as->vm.lock, PT walk, and pmm_frame_pin/unpin
    // whenever a waiter is woken. If zero waiters matched (including max_wake==0
    // or invalid/MMIO addresses), fall back to futex_pin_user_word so NV-SEC-03
    // MMIO and unmapped-address error codes remain 100% preserved.
    if ((op & NEVA_FUTEX_PRIVATE) != 0U) {
        AddressSpace* as = thread->address_space;
        FutexBucket* bucket = &g_futex_buckets[futex_bucket_index(as, uaddr)];
        uint32_t woken = 0U;
        if (max_wake > 0U) {
            uint64_t flags = spinlock_acquire_irqsave(&bucket->lock);
            woken = futex_wake_bucket_locked(bucket, as, uaddr, max_wake);
            spinlock_release(&bucket->lock);
            spinlock_irq_restore(flags);
        }
        if (woken > 0U) {
            uint32_t wake_mask = sched_pick_idle_cpus(woken);
            sched_wake_idle_cpus_if_needed(wake_mask);
            return (int64_t)woken;
        }
        uintptr_t paddr = 0;
        NevaStatus status = futex_pin_user_word(as, uaddr, 0, &paddr);
        if (status != NEVA_STATUS_OK) return status;
        futex_unpin_word(paddr);
        return 0;
    }

    void* key_space = NULL;
    uintptr_t key_addr = 0;
    NevaStatus status = futex_resolve_key(
        thread->address_space, uaddr, op, &key_space, &key_addr);
    if (status != NEVA_STATUS_OK) return status;

    FutexBucket* bucket = &g_futex_buckets[futex_bucket_index(key_space, key_addr)];
    uint64_t flags = spinlock_acquire_irqsave(&bucket->lock);
    uint32_t woken = futex_wake_bucket_locked(bucket, key_space, key_addr, max_wake);
    spinlock_release(&bucket->lock);
    spinlock_irq_restore(flags);
    if (woken > 0U) {
        uint32_t wake_mask = sched_pick_idle_cpus(woken);
        sched_wake_idle_cpus_if_needed(wake_mask);
    }
    return (int64_t)woken;
}

// Caller holds both src_bucket->lock and dst_bucket->lock (Level 2).
static uint32_t futex_requeue_buckets_locked(FutexBucket* src_bucket,
                                             FutexBucket* dst_bucket,
                                             void* key_space, uintptr_t key_addr,
                                             void* key_space2, uintptr_t key_addr2,
                                             uint32_t max_requeue) {
    if (max_requeue == 0U
        || (key_space == key_space2 && key_addr == key_addr2)) {
        return 0U;
    }
    uint32_t requeued = 0U;
    NevaThread* t = src_bucket->head;
    while (t && requeued < max_requeue) {
        NevaThread* next = t->wait.queue_next;
        spinlock_acquire(&t->state_lock);
        if (t->state == THREAD_BLOCKED
            && t->wait.reason == BLOCK_REASON_FUTEX
            && t->wait.futex_key_space == key_space
            && t->wait.futex_key_addr == key_addr) {
            sched_futex_unlink_bucket_locked(t);
            futex_enqueue_bucket_locked(dst_bucket, t, key_space2, key_addr2);
            requeued++;
        }
        spinlock_release(&t->state_lock);
        t = next;
    }
    return requeued;
}

int64_t scheduler_futex_requeue(NevaThread* thread, uintptr_t uaddr,
                                uint32_t op, uint32_t max_wake,
                                uint32_t max_requeue, uintptr_t uaddr2) {
    if (!thread || !thread->address_space) return NEVA_STATUS_INVALID_ARGUMENT;
    if ((op & ~NEVA_FUTEX_FLAGS_MASK) != 0U) return NEVA_STATUS_NOT_SUPPORTED;
    if ((uaddr & 3U) != 0U || (uaddr2 & 3U) != 0U) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }

    AddressSpace* as = thread->address_space;
    void* key_space = NULL;
    uintptr_t key_addr = 0;
    void* key_space2 = NULL;
    uintptr_t key_addr2 = 0;
    int validate_uaddr_if_empty = 0;

    if ((op & NEVA_FUTEX_PRIVATE) != 0U) {
        NevaStatus st2 = futex_resolve_key(as, uaddr2, op, &key_space2, &key_addr2);
        if (st2 != NEVA_STATUS_OK) return st2;
        key_space = as;
        key_addr = uaddr;
        validate_uaddr_if_empty = 1;
    } else {
        NevaStatus status = futex_resolve_key(as, uaddr, op, &key_space, &key_addr);
        if (status != NEVA_STATUS_OK) return status;
        status = futex_resolve_key(as, uaddr2, op, &key_space2, &key_addr2);
        if (status != NEVA_STATUS_OK) return status;
    }

    size_t idx1 = futex_bucket_index(key_space, key_addr);
    size_t idx2 = futex_bucket_index(key_space2, key_addr2);
    uint64_t flags = futex_lock_two_buckets(idx1, idx2);
    uint32_t woken = futex_wake_bucket_locked(
        &g_futex_buckets[idx1], key_space, key_addr, max_wake);
    uint32_t requeued = futex_requeue_buckets_locked(
        &g_futex_buckets[idx1], &g_futex_buckets[idx2],
        key_space, key_addr, key_space2, key_addr2, max_requeue);
    futex_unlock_two_buckets(idx1, idx2, flags);

    if (validate_uaddr_if_empty && (woken + requeued) == 0U) {
        uintptr_t paddr = 0;
        NevaStatus status = futex_pin_user_word(as, uaddr, 0, &paddr);
        if (status != NEVA_STATUS_OK) return status;
        futex_unpin_word(paddr);
    }
    if (woken > 0U) {
        uint32_t wake_mask = sched_pick_idle_cpus(woken);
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
    size_t idx1 = futex_bucket_index(key_space, key_addr);
    size_t idx2 = futex_bucket_index(key_space2, key_addr2);

    uint64_t flags = futex_lock_two_buckets(idx1, idx2);
    const uint32_t* kptr = (const uint32_t*)physical_to_kernel(paddr1);
    uint32_t current_val = __atomic_load_n(kptr, __ATOMIC_ACQUIRE);
    if (current_val != expected) {
        futex_unlock_two_buckets(idx1, idx2, flags);
        futex_unpin_word(paddr1);
        return NEVA_STATUS_WOULD_BLOCK;
    }
    uint32_t woken = futex_wake_bucket_locked(
        &g_futex_buckets[idx1], key_space, key_addr, max_wake);
    uint32_t requeued = futex_requeue_buckets_locked(
        &g_futex_buckets[idx1], &g_futex_buckets[idx2],
        key_space, key_addr, key_space2, key_addr2, max_requeue);
    futex_unlock_two_buckets(idx1, idx2, flags);
    futex_unpin_word(paddr1);

    if (woken > 0U) {
        uint32_t wake_mask = sched_pick_idle_cpus(woken);
        sched_wake_idle_cpus_if_needed(wake_mask);
    }
    return (int64_t)(woken + requeued);
}

void scheduler_futex_wake_private(AddressSpace* as, uintptr_t uaddr,
                                  uint32_t max_wake) {
    if (!as || (uaddr & 3U) != 0U || max_wake == 0U) return;
    FutexBucket* bucket = &g_futex_buckets[futex_bucket_index(as, uaddr)];
    uint64_t flags = spinlock_acquire_irqsave(&bucket->lock);
    uint32_t woken = futex_wake_bucket_locked(bucket, as, uaddr, max_wake);
    spinlock_release(&bucket->lock);
    spinlock_irq_restore(flags);
    if (woken > 0U) {
        uint32_t wake_mask = sched_pick_idle_cpus(woken);
        sched_wake_idle_cpus_if_needed(wake_mask);
    }
}

void scheduler_futex_clear_and_wake(NevaThread* thread, uintptr_t uaddr) {
    if (!thread || !thread->address_space || (uaddr & 3U) != 0U) return;
    AddressSpace* as = thread->address_space;
    uintptr_t paddr = 0;
    if (futex_pin_user_word(as, uaddr, 1, &paddr) != NEVA_STATUS_OK) return;

    size_t idx_shared = futex_bucket_index(NULL, paddr);
    size_t idx_priv = futex_bucket_index(as, uaddr);
    uint64_t flags = futex_lock_two_buckets(idx_shared, idx_priv);
    uint32_t* kptr = (uint32_t*)physical_to_kernel(paddr);
    __atomic_store_n(kptr, 0U, __ATOMIC_RELEASE);
    uint32_t woken = futex_wake_bucket_locked(
        &g_futex_buckets[idx_shared], NULL, paddr, 1U);
    if (woken == 0U) {
        woken = futex_wake_bucket_locked(
            &g_futex_buckets[idx_priv], as, uaddr, 1U);
    }
    futex_unlock_two_buckets(idx_shared, idx_priv, flags);
    futex_unpin_word(paddr);
    if (woken > 0U) {
        uint32_t wake_mask = sched_pick_idle_cpus(woken);
        sched_wake_idle_cpus_if_needed(wake_mask);
    }
}
