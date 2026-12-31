#include "sched_internal.h"
#include "arch_cpu.h"
#include "audit_metrics.h"
#include "cpulocal.h"
#include "event.h"
#include "pager_dependency.h"
#include "pager_wait.h"
#include "service_runtime.h"
#include "timekeeping.h"
#include "timer.h"

#define SCHED_QUANTUM_NS         4000000ULL
#define SCHED_MIN_ARM_NS         100000ULL
#define SCHED_TIMER_HEAP_CAP     SCHED_MAX_THREADS
#define SERVICE_TIMEOUT_BATCH_MAX 64U

// Compact 16-byte min-heap node: 4 entries per 64B cache line, avoiding
// pointer-chasing through 5.5 KiB NevaThread structs during sift operations.
typedef struct {
    uint64_t    deadline_ns;
    NevaThread* thread;
} TimerHeapEntry;

typedef struct {
    _Alignas(64) SpinLock lock;
    uint64_t next_deadline_ns;   // Atomic peek of heap root deadline (INFINITE if empty)
    uint64_t armed_deadline_ns;  // Approximate deadline currently programmed into HW timer
    uint32_t count;
    uint8_t  fresh_from_tick;    // 1 = HW timer was just armed in timer IRQ handler
    uint8_t  initialized;
    TimerHeapEntry entries[SCHED_TIMER_HEAP_CAP];
} CpuTimerHeap;

_Static_assert((sizeof(CpuTimerHeap) % 64U) == 0U, "CpuTimerHeap must be cacheline-sized");

static CpuTimerHeap g_cpu_timers[MAX_CPUS];

static inline uint32_t timer_current_cpu(void) {
    CpuLocal* cl = cpulocal_get();
    uint32_t cpu = cl ? cl->cpu_id : 0U;
    return cpu < MAX_CPUS ? cpu : 0U;
}

static inline uint64_t timer_heap_peek_ns(uint32_t cpu_id) {
    CpuTimerHeap* h = &g_cpu_timers[cpu_id];
    if (!__atomic_load_n(&h->initialized, __ATOMIC_ACQUIRE)) {
        return NEVA_DEADLINE_INFINITE;
    }
    return __atomic_load_n(&h->next_deadline_ns, __ATOMIC_ACQUIRE);
}

static inline void timer_heap_publish_min_locked(CpuTimerHeap* h) {
    uint64_t next = (h->count > 0U) ? h->entries[0].deadline_ns : NEVA_DEADLINE_INFINITE;
    __atomic_store_n(&h->next_deadline_ns, next, __ATOMIC_RELEASE);
    __atomic_store_n(&h->initialized, 1U, __ATOMIC_RELEASE);
}

static void timer_heap_sift_up_locked(CpuTimerHeap* h, uint32_t idx) {
    TimerHeapEntry item = h->entries[idx];
    while (idx > 0U) {
        uint32_t parent = (idx - 1U) >> 1;
        if (h->entries[parent].deadline_ns <= item.deadline_ns) break;
        h->entries[idx] = h->entries[parent];
        __atomic_store_n(&h->entries[idx].thread->wait.deadline_heap_slot,
                         idx + 1U, __ATOMIC_RELEASE);
        idx = parent;
    }
    h->entries[idx] = item;
    __atomic_store_n(&item.thread->wait.deadline_heap_slot,
                     idx + 1U, __ATOMIC_RELEASE);
}

static void timer_heap_sift_down_locked(CpuTimerHeap* h, uint32_t idx) {
    TimerHeapEntry item = h->entries[idx];
    uint32_t count = h->count;
    for (;;) {
        uint32_t left = (idx << 1) + 1U;
        if (left >= count) break;
        uint32_t right = left + 1U;
        uint32_t smallest = (right < count
                             && h->entries[right].deadline_ns < h->entries[left].deadline_ns)
            ? right : left;
        if (item.deadline_ns <= h->entries[smallest].deadline_ns) break;
        h->entries[idx] = h->entries[smallest];
        __atomic_store_n(&h->entries[idx].thread->wait.deadline_heap_slot,
                         idx + 1U, __ATOMIC_RELEASE);
        idx = smallest;
    }
    h->entries[idx] = item;
    __atomic_store_n(&item.thread->wait.deadline_heap_slot,
                     idx + 1U, __ATOMIC_RELEASE);
}

void sched_wait_reset_state_locked(NevaThread* thread) {
    thread->wait.reason = BLOCK_REASON_NONE;
    thread->wait.source = NULL;
    thread->wait.queue_previous = NULL;
    thread->wait.queue_next = NULL;
    thread->wait.deadline_previous = NULL;
    thread->wait.deadline_next = NULL;
    thread->wait.deadline_ns = NEVA_DEADLINE_INFINITE;
    __atomic_store_n(&thread->wait.deadline_heap_slot, 0U, __ATOMIC_RELEASE);
    thread->wait.deadline_cpu = 0U;
    thread->wait.child_selector = 0U;
    thread->wait.child_options = 0U;
    thread->wait.child_selector_type = 0U;
    thread->wait.child_selector_generation = 0U;
    thread->wait.child_selector_id = 0ULL;
    thread->wait.futex_key_space = NULL;
    thread->wait.futex_key_addr = 0U;
}

// Enqueue thread onto the current CPU's binary min-heap (Level 5 leaf lock).
// Caller holds thread->state_lock (Level 3) with IRQs masked.
void sched_deadline_enqueue_state_locked(NevaThread* thread) {
    if (!thread || thread->wait.deadline_ns == NEVA_DEADLINE_INFINITE) return;
    if (__atomic_load_n(&thread->wait.deadline_heap_slot, __ATOMIC_ACQUIRE) != 0U) return;

    uint32_t cpu_id = timer_current_cpu();
    CpuTimerHeap* h = &g_cpu_timers[cpu_id];
    uint64_t dl = thread->wait.deadline_ns;
    int rearm_local = 0;

    spinlock_acquire(&h->lock);
    if (h->count < SCHED_TIMER_HEAP_CAP) {
        uint32_t idx = h->count++;
        h->entries[idx].deadline_ns = dl;
        h->entries[idx].thread = thread;
        thread->wait.deadline_cpu = cpu_id;
        __atomic_store_n(&thread->wait.deadline_heap_slot,
                         idx + 1U, __ATOMIC_RELEASE);
        timer_heap_sift_up_locked(h, idx);
        timer_heap_publish_min_locked(h);
        if (h->entries[0].thread == thread) {
            h->fresh_from_tick = 0U;
            if (h->armed_deadline_ns == 0ULL || dl < h->armed_deadline_ns) {
                rearm_local = 1;
            }
        }
    }
    spinlock_release(&h->lock);

    // If this new local deadline precedes our already-armed hardware timer,
    // advance the local timer immediately so we never wake late even if this
    // CPU stays running instead of switching immediately.
    if (rearm_local && g_scheduler_active) {
        uint64_t now = timekeeping_monotonic_ns();
        uint64_t rem = (dl > now) ? (dl - now) : SCHED_MIN_ARM_NS;
        if (rem < SCHED_QUANTUM_NS) {
            if (rem < SCHED_MIN_ARM_NS) rem = SCHED_MIN_ARM_NS;
            h->armed_deadline_ns = now + rem;
            timer_arm_after_ns(rem);
        }
    }
}

// O(log N) remove from the owning CPU's binary min-heap (Level 5 leaf lock).
// Caller holds thread->state_lock (Level 3).
void sched_deadline_unlink_state_locked(NevaThread* thread) {
    if (!thread) return;
    uint32_t slot = __atomic_load_n(&thread->wait.deadline_heap_slot, __ATOMIC_ACQUIRE);
    if (slot == 0U) return;

    uint32_t cpu_id = thread->wait.deadline_cpu;
    if (cpu_id >= MAX_CPUS) {
        __atomic_store_n(&thread->wait.deadline_heap_slot, 0U, __ATOMIC_RELEASE);
        return;
    }

    CpuTimerHeap* h = &g_cpu_timers[cpu_id];
    spinlock_acquire(&h->lock);
    slot = __atomic_load_n(&thread->wait.deadline_heap_slot, __ATOMIC_ACQUIRE);
    if (slot != 0U) {
        uint32_t idx = slot - 1U;
        if (idx < h->count && h->entries[idx].thread == thread) {
            uint32_t last = --h->count;
            if (idx != last) {
                h->entries[idx] = h->entries[last];
                __atomic_store_n(&h->entries[idx].thread->wait.deadline_heap_slot,
                                 idx + 1U, __ATOMIC_RELEASE);
                if (idx > 0U
                    && h->entries[idx].deadline_ns < h->entries[(idx - 1U) >> 1].deadline_ns) {
                    timer_heap_sift_up_locked(h, idx);
                } else {
                    timer_heap_sift_down_locked(h, idx);
                }
            }
            timer_heap_publish_min_locked(h);
        }
        __atomic_store_n(&thread->wait.deadline_heap_slot, 0U, __ATOMIC_RELEASE);
    }
    spinlock_release(&h->lock);
}

// Lockless hardware timer programming for a running CPU.
void sched_arm_running_timer(uint32_t cpu_id, uint64_t now_ns, int allow_skip_tick) {
    if (cpu_id >= MAX_CPUS) cpu_id = 0U;
    CpuTimerHeap* h = &g_cpu_timers[cpu_id];
    uint64_t next_dl = timer_heap_peek_ns(cpu_id);

    if (allow_skip_tick && h->fresh_from_tick) {
        h->fresh_from_tick = 0U;
        if (next_dl == NEVA_DEADLINE_INFINITE
            || (h->armed_deadline_ns != 0ULL && next_dl >= h->armed_deadline_ns)) {
            return;
        }
    }
    h->fresh_from_tick = 0U;

    if (next_dl == NEVA_DEADLINE_INFINITE) {
        h->armed_deadline_ns = (now_ns != 0ULL) ? (now_ns + SCHED_QUANTUM_NS) : 0ULL;
        timer_rearm();
        return;
    }

    uint64_t now = (now_ns != 0ULL) ? now_ns : timekeeping_monotonic_ns();
    if (next_dl <= now) {
        h->armed_deadline_ns = now + SCHED_MIN_ARM_NS;
        timer_arm_after_ns(SCHED_MIN_ARM_NS);
        return;
    }
    uint64_t rem = next_dl - now;
    if (rem >= SCHED_QUANTUM_NS) {
        h->armed_deadline_ns = now + SCHED_QUANTUM_NS;
        timer_rearm();
    } else {
        if (rem < SCHED_MIN_ARM_NS) rem = SCHED_MIN_ARM_NS;
        h->armed_deadline_ns = now + rem;
        timer_arm_after_ns(rem);
    }
}

// Lockless hardware timer programming for an idle CPU: disarm when this CPU's
// local timer heap is empty, otherwise arm for the heap root.
void sched_arm_idle_timer(uint32_t cpu_id) {
    if (cpu_id >= MAX_CPUS) cpu_id = 0U;
    CpuTimerHeap* h = &g_cpu_timers[cpu_id];
    h->fresh_from_tick = 0U;

    uint64_t next_dl = timer_heap_peek_ns(cpu_id);
    if (next_dl == NEVA_DEADLINE_INFINITE) {
        h->armed_deadline_ns = NEVA_DEADLINE_INFINITE;
        timer_disarm();
        return;
    }
    uint64_t now = timekeeping_monotonic_ns();
    uint64_t delta_ns = (next_dl > now) ? (next_dl - now) : SCHED_MIN_ARM_NS;
    if (delta_ns < SCHED_MIN_ARM_NS) delta_ns = SCHED_MIN_ARM_NS;
    h->armed_deadline_ns = now + delta_ns;
    timer_arm_after_ns(delta_ns);
}

void scheduler_rearm_local_timer(void) {
    if (!g_scheduler_active) {
        timer_rearm();
        return;
    }
    CpuLocal* cl = cpulocal_get();
    if (!cl) {
        timer_rearm();
        return;
    }
    uint32_t cpu_id = (cl->cpu_id < MAX_CPUS) ? cl->cpu_id : 0U;
    if (cl->current_thread != NULL) {
        sched_arm_running_timer(cpu_id, 0ULL, 0);
        g_cpu_timers[cpu_id].fresh_from_tick = 1U;
    } else {
        sched_arm_idle_timer(cpu_id);
    }
}

// Cancel a blocked thread while caller holds g_sched_lock (Level 1) and does NOT
// hold thread->state_lock, g_event_lock, or any FutexBucket.lock.
PagerRequestWaiter* sched_wait_cancel_sched_locked(NevaThread* thread,
                                                   NevaStatus status,
                                                   int make_runnable) {
    if (!thread) return NULL;

    for (;;) {
        spinlock_acquire(&thread->state_lock);
        BlockReason reason = thread->wait.reason;
        if (reason == BLOCK_REASON_NONE) {
            spinlock_release(&thread->state_lock);
            return NULL;
        }
        if (reason == BLOCK_REASON_FUTEX) {
            spinlock_release(&thread->state_lock);
            // Acquires FutexBucket.lock (Level 2) -> thread->state_lock (Level 3).
            if (sched_futex_cancel_waiter(thread, status, make_runnable,
                                          NEVA_DEADLINE_INFINITE) >= 0) {
                return NULL;
            }
            continue;
        }
        if (reason == BLOCK_REASON_EVENT || reason == BLOCK_REASON_EVENT_ANY) {
            spinlock_release(&thread->state_lock);
            // Acquires g_event_lock (Level 2) -> thread->state_lock (Level 3).
            spinlock_acquire(&g_event_lock);
            (void)sched_event_cancel_waiter_event_locked(
                thread, status, make_runnable, NEVA_DEADLINE_INFINITE);
            spinlock_release(&g_event_lock);
            return NULL;
        }
        if (reason == BLOCK_REASON_PAGER) {
            PagerRequestWaiter* pw = pager_wait_state_cancel(thread, make_runnable);
            if (make_runnable && thread->state == THREAD_READY) {
                uint64_t now_ns = (thread->priority == THREAD_PRIORITY_LOW)
                    ? timekeeping_monotonic_ns() : 0ULL;
                sched_runq_enqueue_state_locked(thread, now_ns);
            }
            spinlock_release(&thread->state_lock);
            return pw;
        }

        // SLEEP, CHILD, SIGNAL, IPC_CALL, IPC_RECEIVE, IPC_ASYNC
        sched_deadline_unlink_state_locked(thread);
        if (status != NEVA_STATUS_OK
            && (reason == BLOCK_REASON_IPC_CALL
                || reason == BLOCK_REASON_IPC_ASYNC)) {
            thread->ipc_reply_x[0] = (uint64_t)(int64_t)status;
            __atomic_store_n(&thread->ipc_reply_staged, 1U, __ATOMIC_RELEASE);
        } else if (thread->kernel_sp && (reason == BLOCK_REASON_SIGNAL
                                         || reason == BLOCK_REASON_CHILD)) {
            ((TrapFrame*)thread->kernel_sp)->x[0] = (uint64_t)(int64_t)status;
        }
        sched_wait_reset_state_locked(thread);
        if (make_runnable) {
            uint64_t now_ns = (thread->priority == THREAD_PRIORITY_LOW)
                ? timekeeping_monotonic_ns() : 0ULL;
            sched_make_runnable_state_locked(thread, now_ns);
        }
        spinlock_release(&thread->state_lock);
        return NULL;
    }
}

void sched_finish_pager_wait_cancel(PagerRequestWaiter* waiter) {
    if (!waiter) return;
    (void)pager_request_waiter_finish_scheduler_cancel(waiter, NULL);
}

NevaStatus scheduler_pager_wait_begin(PagerRequestWaiter* waiter) {
    if (!waiter) return NEVA_STATUS_INVALID_ARGUMENT;
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    NevaThread* thread = waiter->thread;
    if (thread) spinlock_acquire(&thread->state_lock);
    NevaStatus status = pager_wait_state_begin(waiter);
    if (status == NEVA_STATUS_OK && thread) {
        sched_runq_remove_state_locked(thread);
    }
    if (thread) spinlock_release(&thread->state_lock);
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    return status;
}

NevaStatus scheduler_pager_wait_complete(PagerRequestWaiter* waiter,
                                         NevaStatus terminal_status) {
    if (!waiter) return NEVA_STATUS_INVALID_ARGUMENT;
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    NevaThread* thread = waiter->thread;
    if (thread) spinlock_acquire(&thread->state_lock);
    NevaStatus status = pager_wait_state_complete(waiter, terminal_status);
    int wake_cpu = -1;
    if (status == NEVA_STATUS_OK && thread && thread->state == THREAD_READY) {
        uint64_t now_ns = (thread->priority == THREAD_PRIORITY_LOW)
            ? timekeeping_monotonic_ns() : 0ULL;
        sched_runq_enqueue_state_locked(thread, now_ns);
        wake_cpu = sched_pick_idle_cpu_for_thread(thread);
    }
    if (thread) spinlock_release(&thread->state_lock);
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    if (status == NEVA_STATUS_OK) {
        pager_dependency_release(thread);
        pager_request_waiter_unpin(waiter);
        sched_wake_idle_cpu_if_needed(wake_cpu);
    }
    return status;
}

void scheduler_block_thread(NevaThread* thread, BlockReason reason) {
    scheduler_block_thread_until(thread, reason, NEVA_DEADLINE_INFINITE);
}

void scheduler_block_thread_until(NevaThread* thread, BlockReason reason,
                                  uint64_t deadline_ns) {
    if (!thread || reason == BLOCK_REASON_NONE) return;
    uint64_t flags = spinlock_acquire_irqsave(&thread->state_lock);
    if (thread->wait.reason == BLOCK_REASON_NONE
        && thread->state < THREAD_DYING) {
        thread->wait.reason = reason;
        thread->wait.deadline_ns = deadline_ns;
        sched_deadline_enqueue_state_locked(thread);
        sched_mark_blocked_state_locked(thread);
    }
    spinlock_release(&thread->state_lock);
    spinlock_irq_restore(flags);
}

int scheduler_commit_current_block(NevaThread* thread) {
    if (!thread) return 0;
    uint64_t flags = spinlock_acquire_irqsave(&thread->state_lock);
    int must_switch = thread->state == THREAD_BLOCKED
        || thread->state == THREAD_STOPPED
        || thread->state >= THREAD_DYING;
    if (!must_switch && thread->state == THREAD_READY
        && cpulocal_current_thread() == thread) {
        sched_runq_remove_state_locked(thread);
        __atomic_store_n(&thread->state, THREAD_RUNNING, __ATOMIC_RELEASE);
        __atomic_store_n(&thread->running_cpu, cpulocal_get()->cpu_id, __ATOMIC_RELEASE);
    }
    spinlock_release(&thread->state_lock);
    spinlock_irq_restore(flags);
    return must_switch;
}

void scheduler_cancel_current_block(NevaThread* thread) {
    if (!thread) return;
    // Fast path for non-pager/non-event/non-futex blocks (e.g., IPC_CALL).
    uint64_t flags = spinlock_acquire_irqsave(&thread->state_lock);
    BlockReason reason = thread->wait.reason;
    if (reason != BLOCK_REASON_PAGER && reason != BLOCK_REASON_EVENT
        && reason != BLOCK_REASON_EVENT_ANY && reason != BLOCK_REASON_FUTEX) {
        if (reason != BLOCK_REASON_NONE) {
            sched_deadline_unlink_state_locked(thread);
            __atomic_store_n(&thread->ipc_reply_staged, 0U, __ATOMIC_RELEASE);
            if (thread->kernel_sp && (reason == BLOCK_REASON_IPC_CALL
                                      || reason == BLOCK_REASON_IPC_ASYNC
                                      || reason == BLOCK_REASON_SIGNAL
                                      || reason == BLOCK_REASON_CHILD)) {
                ((TrapFrame*)thread->kernel_sp)->x[0] =
                    (uint64_t)(int64_t)NEVA_STATUS_CANCELLED;
            }
            sched_wait_reset_state_locked(thread);
        }
        if (thread->state == THREAD_BLOCKED) {
            __atomic_store_n(&thread->state, THREAD_RUNNING, __ATOMIC_RELEASE);
        } else if (thread->state == THREAD_STOPPED) {
            thread->stop_resume_state = THREAD_READY;
        }
        spinlock_release(&thread->state_lock);
        spinlock_irq_restore(flags);
        return;
    }
    spinlock_release(&thread->state_lock);
    spinlock_irq_restore(flags);

    flags = spinlock_acquire_irqsave(&g_sched_lock);
    PagerRequestWaiter* pager_waiter = sched_wait_cancel_sched_locked(
        thread, NEVA_STATUS_CANCELLED, 0);
    spinlock_acquire(&thread->state_lock);
    if (thread->state == THREAD_BLOCKED) {
        __atomic_store_n(&thread->state, THREAD_RUNNING, __ATOMIC_RELEASE);
    } else if (thread->state == THREAD_STOPPED) {
        thread->stop_resume_state = THREAD_READY;
    }
    spinlock_release(&thread->state_lock);
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    sched_finish_pager_wait_cancel(pager_waiter);
}

// Unblock a protocol wait after its producer has filled the saved return frame.
// Fast path (IPC_CALL / IPC_RECEIVE / IPC_ASYNC / SLEEP / NONE) runs with ONLY
// thread->state_lock + target rq->lock — zero g_sched_lock!
void scheduler_unblock(NevaThread* t) {
    if (!t) return;
    uint64_t flags = spinlock_acquire_irqsave(&t->state_lock);
    if (t->state != THREAD_BLOCKED
        && !(t->state == THREAD_STOPPED && t->wait.reason != BLOCK_REASON_NONE)) {
        spinlock_release(&t->state_lock);
        spinlock_irq_restore(flags);
        return;
    }
    BlockReason reason = t->wait.reason;
    if (reason != BLOCK_REASON_PAGER && reason != BLOCK_REASON_EVENT
        && reason != BLOCK_REASON_EVENT_ANY && reason != BLOCK_REASON_FUTEX) {
        sched_deadline_unlink_state_locked(t);
        if (t->kernel_sp && (reason == BLOCK_REASON_SIGNAL
                             || reason == BLOCK_REASON_CHILD)) {
            ((TrapFrame*)t->kernel_sp)->x[0] = (uint64_t)(int64_t)NEVA_STATUS_OK;
        }
        sched_wait_reset_state_locked(t);
        uint64_t now_ns = (t->priority == THREAD_PRIORITY_LOW)
            ? timekeeping_monotonic_ns() : 0ULL;
        sched_make_runnable_state_locked(t, now_ns);
        int wake_cpu = (t->state == THREAD_READY)
            ? sched_pick_idle_cpu_for_thread(t) : -1;
        spinlock_release(&t->state_lock);
        spinlock_irq_restore(flags);
        sched_wake_idle_cpu_if_needed(wake_cpu);
        return;
    }
    spinlock_release(&t->state_lock);
    spinlock_irq_restore(flags);

    flags = spinlock_acquire_irqsave(&g_sched_lock);
    PagerRequestWaiter* pager_waiter = NULL;
    int wake_cpu = -1;
    if (t->state == THREAD_BLOCKED
        || (t->state == THREAD_STOPPED && t->wait.reason != BLOCK_REASON_NONE)) {
        pager_waiter = sched_wait_cancel_sched_locked(t, NEVA_STATUS_OK, 1);
        if (__atomic_load_n(&t->state, __ATOMIC_ACQUIRE) == THREAD_READY) {
            wake_cpu = sched_pick_idle_cpu_for_thread(t);
        }
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    sched_finish_pager_wait_cancel(pager_waiter);
    sched_wake_idle_cpu_if_needed(wake_cpu);
}

// Atomically stage up to 6 IPC return/delivery registers and wake a blocked
// thread under state_lock, guaranteeing mutual exclusion with signal
// cancellation and timeout expiry without touching another CPU's live
// TrapFrame (NV-C02).
int scheduler_unblock_ipc_regs(NevaThread* thread, BlockReason expected_reason,
                               const uint64_t* regs, uint8_t count) {
    if (!thread || !regs || count == 0U || count > NEVA_IPC_REPLY_STAGED_MAX) {
        return 0;
    }
    uint64_t flags = spinlock_acquire_irqsave(&thread->state_lock);
    if ((thread->state != THREAD_BLOCKED && thread->state != THREAD_STOPPED)
        || thread->wait.reason != expected_reason) {
        spinlock_release(&thread->state_lock);
        spinlock_irq_restore(flags);
        return 0;
    }
    for (uint8_t i = 0; i < count; i++) {
        thread->ipc_reply_x[i] = regs[i];
    }
    __atomic_store_n(&thread->ipc_reply_staged, count, __ATOMIC_RELEASE);
    sched_deadline_unlink_state_locked(thread);
    sched_wait_reset_state_locked(thread);
    uint64_t now_ns = (thread->priority == THREAD_PRIORITY_LOW)
        ? timekeeping_monotonic_ns() : 0ULL;
    sched_make_runnable_state_locked(thread, now_ns);
    int wake_cpu = (thread->state == THREAD_READY)
        ? sched_pick_idle_cpu_for_thread(thread) : -1;
    spinlock_release(&thread->state_lock);
    spinlock_irq_restore(flags);
    sched_wake_idle_cpu_if_needed(wake_cpu);
    return 1;
}

int scheduler_unblock_ipc_reply(NevaThread* thread, BlockReason expected_reason,
                                uint64_t x0, uint64_t x1, uint64_t x2,
                                uint8_t count) {
    if (count > 3U) return 0;
    uint64_t regs[3] = { x0, x1, x2 };
    return scheduler_unblock_ipc_regs(thread, expected_reason, regs, count);
}

// ============================================================================
// Per-CPU Min-Heap Timer Tick & Sleep Wakeup
// ============================================================================

typedef struct {
    NevaThread* threads[SERVICE_TIMEOUT_BATCH_MAX];
    uint64_t    deadlines[SERVICE_TIMEOUT_BATCH_MAX];
    uint32_t    count;
} ExpiredHeapBatch;

typedef struct {
    NevaThread* threads[SERVICE_TIMEOUT_BATCH_MAX];
    BlockReason reasons[SERVICE_TIMEOUT_BATCH_MAX];
    uint32_t    count;
} ServiceTimeoutBatch;

static void tick_process_service_timeouts(const ServiceTimeoutBatch* batch,
                                          uint64_t now_ns) {
    if (batch->count == 0U) return;
    int timed_out[SERVICE_TIMEOUT_BATCH_MAX];
    for (uint32_t i = 0; i < batch->count; i++) {
        timed_out[i] = service_wait_timed_out(batch->threads[i], batch->reasons[i]);
    }
    uint32_t woke = 0U;
    for (uint32_t i = 0; i < batch->count; i++) {
        NevaThread* thread = batch->threads[i];
        BlockReason reason = batch->reasons[i];
        if (timed_out[i]) {
            uint64_t flags = spinlock_acquire_irqsave(&thread->state_lock);
            if ((thread->state == THREAD_BLOCKED || thread->state == THREAD_STOPPED)
                && thread->wait.reason == reason) {
                sched_deadline_unlink_state_locked(thread);
                thread->ipc_reply_x[0] = (uint64_t)(int64_t)NEVA_STATUS_TIMED_OUT;
                __atomic_store_n(&thread->ipc_reply_staged, 1U, __ATOMIC_RELEASE);
                sched_wait_reset_state_locked(thread);
                sched_make_runnable_state_locked(thread, now_ns);
                if (thread->state == THREAD_READY) woke++;
            }
            spinlock_release(&thread->state_lock);
            spinlock_irq_restore(flags);
        }
        sched_thread_unpin_ref(thread);
    }
    if (woke > 0U) {
        uint32_t wake_mask = sched_pick_idle_cpus(woke);
        sched_wake_idle_cpus_if_needed(wake_mask);
    }
}

static __attribute__((noinline)) void scheduler_tick_expire_slow(uint32_t cpu_id,
                                                                 uint64_t now) {
    CpuTimerHeap* h = &g_cpu_timers[cpu_id];
    for (;;) {
        ExpiredHeapBatch expired = { .count = 0U };
        int more = 0;

        uint64_t flags = spinlock_acquire_irqsave(&h->lock);
        while (h->count > 0U && now >= h->entries[0].deadline_ns) {
            if (expired.count >= SERVICE_TIMEOUT_BATCH_MAX) {
                more = 1;
                break;
            }
            NevaThread* t = h->entries[0].thread;
            uint64_t dl = h->entries[0].deadline_ns;
            if (__atomic_load_n(&t->lifecycle_refs, __ATOMIC_RELAXED) >= UINT16_MAX) {
                break;
            }
            // Pin lifecycle_refs BEFORE removing from heap and dropping h->lock.
            __atomic_fetch_add(&t->lifecycle_refs, 1U, __ATOMIC_ACQ_REL);
            __atomic_store_n(&t->wait.deadline_heap_slot, 0U, __ATOMIC_RELEASE);

            uint32_t last = --h->count;
            if (last > 0U) {
                h->entries[0] = h->entries[last];
                __atomic_store_n(&h->entries[0].thread->wait.deadline_heap_slot,
                                 1U, __ATOMIC_RELEASE);
                timer_heap_sift_down_locked(h, 0U);
            }
            expired.threads[expired.count] = t;
            expired.deadlines[expired.count] = dl;
            expired.count++;
        }
        timer_heap_publish_min_locked(h);
        spinlock_release(&h->lock);
        spinlock_irq_restore(flags);

        if (expired.count == 0U) break;

        ServiceTimeoutBatch svc_batch = { .count = 0U };
        uint32_t woke = 0U;
        for (uint32_t i = 0; i < expired.count; i++) {
            NevaThread* t = expired.threads[i];
            uint64_t dl = expired.deadlines[i];
            int keep_pin = 0;

            flags = spinlock_acquire_irqsave(&t->state_lock);
            BlockReason reason = t->wait.reason;
            uint64_t cur_dl = t->wait.deadline_ns;
            if (reason == BLOCK_REASON_NONE || cur_dl != dl
                || __atomic_load_n(&t->wait.deadline_heap_slot, __ATOMIC_ACQUIRE) != 0U) {
                // Already woken or re-armed with a newer deadline.
                spinlock_release(&t->state_lock);
                spinlock_irq_restore(flags);
                sched_thread_unpin_ref(t);
                continue;
            }

            if (reason == BLOCK_REASON_SLEEP || reason == BLOCK_REASON_CHILD) {
                NevaStatus st = (reason == BLOCK_REASON_SLEEP)
                    ? NEVA_STATUS_OK : NEVA_STATUS_TIMED_OUT;
                if (reason == BLOCK_REASON_CHILD && t->kernel_sp) {
                    ((TrapFrame*)t->kernel_sp)->x[0] = (uint64_t)(int64_t)st;
                }
                sched_wait_reset_state_locked(t);
                sched_make_runnable_state_locked(t, now);
                if (t->state == THREAD_READY) woke++;
                spinlock_release(&t->state_lock);
                spinlock_irq_restore(flags);
            } else if (reason == BLOCK_REASON_IPC_CALL
                       || reason == BLOCK_REASON_IPC_ASYNC) {
                t->wait.deadline_ns = NEVA_DEADLINE_INFINITE;
                svc_batch.threads[svc_batch.count] = t;
                svc_batch.reasons[svc_batch.count] = reason;
                svc_batch.count++;
                keep_pin = 1;
                spinlock_release(&t->state_lock);
                spinlock_irq_restore(flags);
            } else if (reason == BLOCK_REASON_FUTEX) {
                spinlock_release(&t->state_lock);
                spinlock_irq_restore(flags);
                int rc = sched_futex_cancel_waiter(t, NEVA_STATUS_TIMED_OUT, 1, dl);
                if (rc > 0) woke++;
            } else if (reason == BLOCK_REASON_EVENT
                       || reason == BLOCK_REASON_EVENT_ANY) {
                spinlock_release(&t->state_lock);
                spinlock_irq_restore(flags);
                flags = spinlock_acquire_irqsave(&g_event_lock);
                int rc = sched_event_cancel_waiter_event_locked(
                    t, NEVA_STATUS_TIMED_OUT, 1, dl);
                spinlock_release(&g_event_lock);
                spinlock_irq_restore(flags);
                if (rc > 0) {
                    audit_metric_add(AUDIT_METRIC_EVENT_WAKE_TIMED_OUT, 1);
                    woke++;
                }
            } else {
                spinlock_release(&t->state_lock);
                spinlock_irq_restore(flags);
            }

            if (!keep_pin) {
                sched_thread_unpin_ref(t);
            }
        }

        if (woke > 0U) {
            uint32_t wake_mask = sched_pick_idle_cpus(woke);
            sched_wake_idle_cpus_if_needed(wake_mask);
        }
        tick_process_service_timeouts(&svc_batch, now);
        if (!more) break;
    }
}

void scheduler_tick(void) {
    uint32_t cpu_id = timer_current_cpu();
    uint64_t next_dl = timer_heap_peek_ns(cpu_id);
    // Lockless empty/future-deadline fast skip (>99% of 4ms ticks take 0 locks
    // and zero stack canary / 2 KiB batch frame overhead).
    if (__builtin_expect(next_dl == NEVA_DEADLINE_INFINITE, 1)) return;
    uint64_t now = timekeeping_monotonic_ns();
    if (__builtin_expect(now < next_dl, 1)) return;
    scheduler_tick_expire_slow(cpu_id, now);
}

void scheduler_sleep_current(NevaThread* thread, uint64_t milliseconds) {
    if (!thread || milliseconds == 0) return;
    uint64_t deadline_ns = timekeeping_deadline_after_ms_ns(milliseconds);
    uint64_t flags = spinlock_acquire_irqsave(&thread->state_lock);
    if (thread->wait.reason == BLOCK_REASON_NONE
        && thread->state < THREAD_DYING) {
        thread->wait.reason = BLOCK_REASON_SLEEP;
        thread->wait.deadline_ns = deadline_ns;
        sched_deadline_enqueue_state_locked(thread);
        sched_mark_blocked_state_locked(thread);
    }
    spinlock_release(&thread->state_lock);
    spinlock_irq_restore(flags);
}

uint64_t scheduler_uptime_ms(void) {
    return timekeeping_uptime_ms();
}

uint64_t scheduler_uptime_ticks_get(void) {
    return timekeeping_uptime_ticks();
}
