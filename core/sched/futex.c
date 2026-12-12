#include "sched_internal.h"
#include "arch_cpu.h"
#include "physical_access.h"
#include "mmu.h"
#include "neva_abi.h"
#include "timekeeping.h"
#include "user_access.h"

static NevaStatus futex_resolve_key(AddressSpace* as, uintptr_t uaddr,
                                    uint32_t op, uint32_t* val_out,
                                    void** key_space_out,
                                    uintptr_t* key_addr_out) {
    if (!as || (uaddr & 3U) != 0) return NEVA_STATUS_INVALID_ARGUMENT;
    uint32_t val = 0;
    if (copy_from_user(as, &val, uaddr, sizeof(val)) < 0) {
        return NEVA_STATUS_FAULT;
    }
    if (val_out) *val_out = val;
    if ((op & NEVA_FUTEX_PRIVATE) != 0) {
        *key_space_out = as;
        *key_addr_out = uaddr;
        return NEVA_STATUS_OK;
    }
    uintptr_t paddr = 0;
    if (mmu_translate_user(as, uaddr, 0, &paddr) < 0) {
        return NEVA_STATUS_FAULT;
    }
    *key_space_out = NULL;
    *key_addr_out = paddr;
    return NEVA_STATUS_OK;
}

NevaStatus scheduler_futex_wait(NevaThread* thread, uintptr_t uaddr, uint32_t op,
                                uint32_t expected, uint64_t deadline_ns,
                                TrapFrame* frame, int* blocked_out) {
    if (blocked_out) *blocked_out = 0;
    if (!thread || !thread->address_space || !frame || !blocked_out) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }

    AddressSpace* as = thread->address_space;
    void* key_space = NULL;
    uintptr_t key_addr = 0;
    NevaStatus status = futex_resolve_key(
        as, uaddr, op, NULL, &key_space, &key_addr);
    if (status != NEVA_STATUS_OK) return status;

    int wake_cpu = -1;
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    uintptr_t paddr = 0;
    uint32_t current_val = 0;
    if (mmu_translate_user(as, uaddr, 0, &paddr) < 0) {
        status = NEVA_STATUS_FAULT;
    } else {
        const uint32_t* kptr = (const uint32_t*)physical_to_kernel(paddr);
        current_val = __atomic_load_n(kptr, __ATOMIC_ACQUIRE);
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
            thread->wait.source = NULL;
            thread->wait.futex_key_space = key_space;
            thread->wait.futex_key_addr = key_addr;
            thread->wait.deadline_ns = deadline_ns;
            sched_deadline_enqueue_locked(thread);
            if (thread == g_sched_deadline_head) {
                wake_cpu = sched_timer_wake_target_locked(deadline_ns);
            }
            sched_mark_blocked_locked(thread);
            *blocked_out = 1;
            status = NEVA_STATUS_OK;
        }
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    sched_wake_idle_cpu_if_needed(wake_cpu);
    return status;
}

static uint32_t futex_wake_key_locked(void* key_space, uintptr_t key_addr,
                                      uint32_t max_wake) {
    if (max_wake == 0) return 0;
    uint32_t woken = 0;
    for (int i = 0; i < g_sched_thread_count && woken < max_wake; i++) {
        NevaThread* t = g_sched_threads[i];
        if (!t || t->state != THREAD_BLOCKED
            || t->wait.reason != BLOCK_REASON_FUTEX
            || t->wait.futex_key_space != key_space
            || t->wait.futex_key_addr != key_addr) {
            continue;
        }
        (void)sched_wait_cancel_locked(t, NEVA_STATUS_OK, 1);
        woken++;
    }
    return woken;
}

int64_t scheduler_futex_wake(NevaThread* thread, uintptr_t uaddr, uint32_t op,
                             uint32_t max_wake) {
    if (!thread || !thread->address_space) return NEVA_STATUS_INVALID_ARGUMENT;
    void* key_space = NULL;
    uintptr_t key_addr = 0;
    NevaStatus status = futex_resolve_key(
        thread->address_space, uaddr, op, NULL, &key_space, &key_addr);
    if (status != NEVA_STATUS_OK) return status;

    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    uint32_t woken = futex_wake_key_locked(key_space, key_addr, max_wake);
    int wake_cpu = (woken > 0) ? sched_pick_idle_cpu_locked() : -1;
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    if (woken > 0) arch_cpu_send_event();
    sched_wake_idle_cpu_if_needed(wake_cpu);
    return (int64_t)woken;
}

int64_t scheduler_futex_requeue(NevaThread* thread, uintptr_t uaddr,
                                uint32_t op, uint32_t max_wake,
                                uint32_t max_requeue, uintptr_t uaddr2) {
    if (!thread || !thread->address_space) return NEVA_STATUS_INVALID_ARGUMENT;
    void* key_space = NULL;
    uintptr_t key_addr = 0;
    NevaStatus status = futex_resolve_key(
        thread->address_space, uaddr, op, NULL, &key_space, &key_addr);
    if (status != NEVA_STATUS_OK) return status;

    void* key_space2 = NULL;
    uintptr_t key_addr2 = 0;
    status = futex_resolve_key(
        thread->address_space, uaddr2, op, NULL, &key_space2, &key_addr2);
    if (status != NEVA_STATUS_OK) return status;

    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    uint32_t woken = futex_wake_key_locked(key_space, key_addr, max_wake);
    uint32_t requeued = 0;
    for (int i = 0; i < g_sched_thread_count && requeued < max_requeue; i++) {
        NevaThread* t = g_sched_threads[i];
        if (!t || t->state != THREAD_BLOCKED
            || t->wait.reason != BLOCK_REASON_FUTEX
            || t->wait.futex_key_space != key_space
            || t->wait.futex_key_addr != key_addr) {
            continue;
        }
        t->wait.futex_key_space = key_space2;
        t->wait.futex_key_addr = key_addr2;
        requeued++;
    }
    int wake_cpu = (woken > 0) ? sched_pick_idle_cpu_locked() : -1;
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    if (woken > 0) arch_cpu_send_event();
    sched_wake_idle_cpu_if_needed(wake_cpu);
    return (int64_t)(woken + requeued);
}

void scheduler_futex_wake_private(AddressSpace* as, uintptr_t uaddr,
                                  uint32_t max_wake) {
    if (!as || (uaddr & 3U) != 0) return;
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    uint32_t woken = futex_wake_key_locked(as, uaddr, max_wake);
    int wake_cpu = (woken > 0) ? sched_pick_idle_cpu_locked() : -1;
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    if (woken > 0) arch_cpu_send_event();
    sched_wake_idle_cpu_if_needed(wake_cpu);
}

void scheduler_futex_clear_and_wake(NevaThread* thread, uintptr_t uaddr) {
    if (!thread || !thread->address_space || (uaddr & 3U) != 0) return;
    AddressSpace* as = thread->address_space;
    uintptr_t paddr = 0;
    if (mmu_translate_user(as, uaddr, 1, &paddr) < 0) {
        uint32_t zero = 0;
        if (copy_to_user(as, uaddr, &zero, sizeof(zero)) < 0) return;
        if (mmu_translate_user(as, uaddr, 1, &paddr) < 0) return;
    }

    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    uint32_t woken = 0;
    if (mmu_translate_user(as, uaddr, 1, &paddr) == 0) {
        uint32_t* kptr = (uint32_t*)physical_to_kernel(paddr);
        __atomic_store_n(kptr, 0U, __ATOMIC_RELEASE);
        woken = futex_wake_key_locked(NULL, paddr, 1);
    }
    if (woken == 0) {
        woken = futex_wake_key_locked(as, uaddr, 1);
    }
    int wake_cpu = (woken > 0) ? sched_pick_idle_cpu_locked() : -1;
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    if (woken > 0) arch_cpu_send_event();
    sched_wake_idle_cpu_if_needed(wake_cpu);
}
