#include "sched_internal.h"
#include "arch_cpu.h"
#include "audit_metrics.h"
#include "cpulocal.h"
#include "event.h"
#include "pager_dependency.h"
#include "pager_wait.h"
#include "service_runtime.h"
#include "timekeeping.h"

NevaThread* g_sched_deadline_head;
NevaThread* g_sched_deadline_tail;

void sched_wait_reset_locked(NevaThread* thread) {
    thread->wait = (SchedulerWaitRecord){
        .reason = BLOCK_REASON_NONE,
        .deadline_ns = NEVA_DEADLINE_INFINITE,
    };
}

void sched_deadline_enqueue_locked(NevaThread* thread) {
    if (!thread || thread->wait.deadline_ns == NEVA_DEADLINE_INFINITE) return;
    NevaThread* next = g_sched_deadline_head;
    while (next && next->wait.deadline_ns <= thread->wait.deadline_ns) {
        next = next->wait.deadline_next;
    }
    if (!next) {
        thread->wait.deadline_previous = g_sched_deadline_tail;
        thread->wait.deadline_next = NULL;
        if (g_sched_deadline_tail) g_sched_deadline_tail->wait.deadline_next = thread;
        else g_sched_deadline_head = thread;
        g_sched_deadline_tail = thread;
        return;
    }
    thread->wait.deadline_previous = next->wait.deadline_previous;
    thread->wait.deadline_next = next;
    if (next->wait.deadline_previous) {
        next->wait.deadline_previous->wait.deadline_next = thread;
    } else {
        g_sched_deadline_head = thread;
    }
    next->wait.deadline_previous = thread;
}

void sched_deadline_unlink_locked(NevaThread* thread) {
    if (!thread || (g_sched_deadline_head != thread
                    && thread->wait.deadline_previous == NULL
                    && thread->wait.deadline_next == NULL)) {
        return;
    }
    NevaThread* previous = thread->wait.deadline_previous;
    NevaThread* next = thread->wait.deadline_next;
    if (previous) previous->wait.deadline_next = next;
    else if (g_sched_deadline_head == thread) g_sched_deadline_head = next;
    if (next) next->wait.deadline_previous = previous;
    else if (g_sched_deadline_tail == thread) g_sched_deadline_tail = previous;
    thread->wait.deadline_previous = NULL;
    thread->wait.deadline_next = NULL;
}

static void event_unlink_waiter_locked(NevaEvent* event, NevaThread* thread) {
    event_state_unlink(event, thread);
}

PagerRequestWaiter* sched_wait_cancel_locked(NevaThread* thread,
                                             NevaStatus status,
                                             int make_runnable) {
    if (!thread || thread->wait.reason == BLOCK_REASON_NONE) return NULL;
    if (thread->wait.reason == BLOCK_REASON_PAGER) {
        return pager_wait_state_cancel(thread, make_runnable);
    }
    sched_deadline_unlink_locked(thread);
    if (thread->wait.reason == BLOCK_REASON_EVENT) {
        event_unlink_waiter_locked((NevaEvent*)thread->wait.source, thread);
    }
    if (thread->kernel_sp && (thread->wait.reason == BLOCK_REASON_EVENT
                              || thread->wait.reason == BLOCK_REASON_FUTEX
                              || thread->wait.reason == BLOCK_REASON_SIGNAL
                              || thread->wait.reason == BLOCK_REASON_CHILD
                              || (status != NEVA_STATUS_OK
                                  && (thread->wait.reason
                                          == BLOCK_REASON_IPC_CALL
                                      || thread->wait.reason
                                          == BLOCK_REASON_IPC_ASYNC)))) {
        ((TrapFrame*)thread->kernel_sp)->x[0] = (uint64_t)(int64_t)status;
    }
    sched_wait_reset_locked(thread);
    if (make_runnable) sched_make_runnable_locked(thread);
    return NULL;
}

void sched_finish_pager_wait_cancel(PagerRequestWaiter* waiter) {
    if (!waiter) return;
    // Request termination cancels any queued delivery and resolves the exact
    // mapped grant owner. Do not retain a process pointer across cancellation.
    (void)pager_request_waiter_finish_scheduler_cancel(waiter, NULL);
}

NevaStatus scheduler_pager_wait_begin(PagerRequestWaiter* waiter) {
    if (!waiter) return NEVA_STATUS_INVALID_ARGUMENT;
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    NevaStatus status = pager_wait_state_begin(waiter);
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    return status;
}

NevaStatus scheduler_pager_wait_complete(PagerRequestWaiter* waiter,
                                         NevaStatus terminal_status) {
    if (!waiter) return NEVA_STATUS_INVALID_ARGUMENT;
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    NevaStatus status = pager_wait_state_complete(waiter, terminal_status);
    int wake_cpu = (status == NEVA_STATUS_OK)
        ? sched_pick_idle_cpu_locked() : -1;
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    if (status == NEVA_STATUS_OK) {
        pager_dependency_release(waiter->thread);
        pager_request_waiter_unpin(waiter);
        arch_cpu_send_event();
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
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    if (thread->wait.reason == BLOCK_REASON_NONE
        && thread->state < THREAD_DYING) {
        thread->wait.reason = reason;
        thread->wait.deadline_ns = deadline_ns;
        sched_deadline_enqueue_locked(thread);
        sched_mark_blocked_locked(thread);
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
}

int scheduler_commit_current_block(NevaThread* thread) {
    if (!thread) return 0;
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    int must_switch = thread->state == THREAD_BLOCKED
        || thread->state == THREAD_STOPPED
        || thread->state >= THREAD_DYING;
    if (!must_switch && thread->state == THREAD_READY
        && cpulocal_current_thread() == thread) {
        thread->state = THREAD_RUNNING;
        thread->running_cpu = cpulocal_get()->cpu_id;
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    return must_switch;
}

void scheduler_cancel_current_block(NevaThread* thread) {
    if (!thread) return;
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    PagerRequestWaiter* pager_waiter = sched_wait_cancel_locked(
        thread, NEVA_STATUS_CANCELLED, 0);
    if (thread->state == THREAD_BLOCKED) {
        thread->state = THREAD_RUNNING;
    } else if (thread->state == THREAD_STOPPED) {
        thread->stop_resume_state = THREAD_READY;
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    sched_finish_pager_wait_cancel(pager_waiter);
}

// Unblock a protocol wait after its producer has filled the saved return frame.
void scheduler_unblock(NevaThread* t) {
    if (!t) return;
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    PagerRequestWaiter* pager_waiter = NULL;
    int woke = 0;
    if (t->state == THREAD_BLOCKED || (t->state == THREAD_STOPPED
                                       && t->wait.reason != BLOCK_REASON_NONE)) {
        pager_waiter = sched_wait_cancel_locked(t, NEVA_STATUS_OK, 1);
        woke = (t->state == THREAD_READY);
    }
    int wake_cpu = woke ? sched_pick_idle_cpu_locked() : -1;
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    sched_finish_pager_wait_cancel(pager_waiter);
    sched_wake_idle_cpu_if_needed(wake_cpu);
}

// ============================================================================
// Timer Tick & Sleep Wakeup
// ============================================================================

typedef struct ServiceTimeoutBatch {
    NevaThread* threads[SCHED_MAX_THREADS];
    BlockReason reasons[SCHED_MAX_THREADS];
    uint32_t count;
} ServiceTimeoutBatch;

static void tick_expire_one_locked(NevaThread* thread,
                                   ServiceTimeoutBatch* batch) {
    switch (thread->wait.reason) {
    case BLOCK_REASON_SLEEP:
        sched_wait_cancel_locked(thread, NEVA_STATUS_OK, 1);
        break;
    case BLOCK_REASON_EVENT:
        audit_metric_add(AUDIT_METRIC_EVENT_WAKE_TIMED_OUT, 1);
        sched_wait_cancel_locked(thread, NEVA_STATUS_TIMED_OUT, 1);
        break;
    case BLOCK_REASON_FUTEX:
        sched_wait_cancel_locked(thread, NEVA_STATUS_TIMED_OUT, 1);
        break;
    case BLOCK_REASON_CHILD:
        sched_wait_cancel_locked(thread, NEVA_STATUS_TIMED_OUT, 1);
        break;
    case BLOCK_REASON_IPC_CALL:
    case BLOCK_REASON_IPC_ASYNC:
        sched_deadline_unlink_locked(thread);
        thread->wait.deadline_ns = NEVA_DEADLINE_INFINITE;
        if (batch->count < SCHED_MAX_THREADS) {
            batch->threads[batch->count] = thread;
            batch->reasons[batch->count] = thread->wait.reason;
            batch->count++;
        }
        break;
    default:
        sched_deadline_unlink_locked(thread);
        break;
    }
}

static void tick_process_service_timeouts(const ServiceTimeoutBatch* batch) {
    for (uint32_t i = 0; i < batch->count; i++) {
        NevaThread* thread = batch->threads[i];
        BlockReason reason = batch->reasons[i];
        if (!service_wait_timed_out(thread, reason)) continue;
        uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
        if ((thread->state == THREAD_BLOCKED || thread->state == THREAD_STOPPED)
            && thread->wait.reason == reason) {
            sched_wait_cancel_locked(thread, NEVA_STATUS_TIMED_OUT, 1);
        }
        spinlock_release(&g_sched_lock);
        spinlock_irq_restore(flags);
    }
}

void scheduler_tick(void) {
    uint64_t now = timekeeping_monotonic_ns();
    ServiceTimeoutBatch batch = { 0 };
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);

    // Deadlines are sorted and use the system-wide architectural counter, so
    // every local timer can service the head without scanning the thread table.
    while (g_sched_deadline_head && now >= g_sched_deadline_head->wait.deadline_ns) {
        tick_expire_one_locked(g_sched_deadline_head, &batch);
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    tick_process_service_timeouts(&batch);
}

void scheduler_sleep_current(NevaThread* thread, uint64_t milliseconds) {
    if (!thread || milliseconds == 0) return;
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    if (thread->wait.reason == BLOCK_REASON_NONE
        && thread->state < THREAD_DYING) {
        thread->wait.reason = BLOCK_REASON_SLEEP;
        thread->wait.deadline_ns = timekeeping_deadline_after_ms_ns(milliseconds);
        sched_deadline_enqueue_locked(thread);
        sched_mark_blocked_locked(thread);
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
}

uint64_t scheduler_uptime_ms(void) {
    return timekeeping_uptime_ms();
}

uint64_t scheduler_uptime_ticks_get(void) {
    return timekeeping_uptime_ticks();
}
