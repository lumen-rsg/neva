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

NevaThread* g_sched_deadline_head;
NevaThread* g_sched_deadline_tail;

#define SCHED_QUANTUM_NS 4000000ULL
#define SCHED_MIN_ARM_NS  100000ULL

void sched_arm_running_timer_locked(uint32_t cpu_id) {
    if (g_sched_timer_cpu == (int)cpu_id) {
        g_sched_timer_cpu = -1;
        g_sched_timer_deadline_ns = NEVA_DEADLINE_INFINITE;
    }
    uint64_t delta_ns = SCHED_QUANTUM_NS;
    if (g_sched_deadline_head) {
        uint64_t now = timekeeping_monotonic_ns();
        uint64_t dl = g_sched_deadline_head->wait.deadline_ns;
        if (dl <= now) {
            delta_ns = SCHED_MIN_ARM_NS;
        } else {
            uint64_t rem = dl - now;
            if (rem < delta_ns) delta_ns = rem;
        }
    }
    timer_arm_after_ns(delta_ns);
}

void sched_arm_idle_timer_locked(uint32_t cpu_id) {
    uint64_t next_dl = g_sched_deadline_head
        ? g_sched_deadline_head->wait.deadline_ns : NEVA_DEADLINE_INFINITE;
    if (next_dl == NEVA_DEADLINE_INFINITE) {
        if (g_sched_timer_cpu == (int)cpu_id) {
            g_sched_timer_cpu = -1;
            g_sched_timer_deadline_ns = NEVA_DEADLINE_INFINITE;
        }
        timer_disarm();
        return;
    }
    if (g_sched_timer_cpu == -1 || g_sched_timer_cpu == (int)cpu_id
        || next_dl < g_sched_timer_deadline_ns) {
        g_sched_timer_cpu = (int)cpu_id;
        g_sched_timer_deadline_ns = next_dl;
        uint64_t now = timekeeping_monotonic_ns();
        uint64_t delta_ns = (next_dl > now) ? (next_dl - now) : SCHED_MIN_ARM_NS;
        timer_arm_after_ns(delta_ns);
    } else {
        timer_disarm();
    }
}

int sched_timer_wake_target_locked(uint64_t new_deadline_ns) {
    if (g_sched_timer_cpu >= 0 && new_deadline_ns < g_sched_timer_deadline_ns) {
        int cpu = g_sched_timer_cpu;
        g_sched_timer_cpu = -1;
        g_sched_timer_deadline_ns = NEVA_DEADLINE_INFINITE;
        return cpu;
    }
    return -1;
}

void scheduler_rearm_local_timer(void) {
    if (!g_scheduler_active) {
        timer_rearm();
        return;
    }
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    CpuLocal* cl = cpulocal_get();
    if (cl && cl->current_thread != NULL) {
        sched_arm_running_timer_locked(cl->cpu_id);
    } else if (cl) {
        sched_arm_idle_timer_locked(cl->cpu_id);
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
}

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
        PagerRequestWaiter* pw = pager_wait_state_cancel(thread, make_runnable);
        if (make_runnable && thread->state == THREAD_READY) {
            sched_runq_enqueue_locked(thread);
        }
        return pw;
    }
    sched_deadline_unlink_locked(thread);
    if (thread->wait.reason == BLOCK_REASON_EVENT) {
        event_unlink_waiter_locked((NevaEvent*)thread->wait.source, thread);
    } else if (thread->wait.reason == BLOCK_REASON_EVENT_ANY) {
        sched_event_any_unlink_locked(thread);
    } else if (thread->wait.reason == BLOCK_REASON_FUTEX) {
        sched_futex_unlink_locked(thread);
    }
    if (thread->kernel_sp && (thread->wait.reason == BLOCK_REASON_EVENT
                              || thread->wait.reason == BLOCK_REASON_EVENT_ANY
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
    if (status == NEVA_STATUS_OK && waiter->thread) {
        sched_runq_remove_locked(waiter->thread);
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    return status;
}

NevaStatus scheduler_pager_wait_complete(PagerRequestWaiter* waiter,
                                         NevaStatus terminal_status) {
    if (!waiter) return NEVA_STATUS_INVALID_ARGUMENT;
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    NevaStatus status = pager_wait_state_complete(waiter, terminal_status);
    if (status == NEVA_STATUS_OK && waiter->thread
        && waiter->thread->state == THREAD_READY) {
        sched_runq_enqueue_locked(waiter->thread);
    }
    int wake_cpu = (status == NEVA_STATUS_OK)
        ? sched_pick_idle_cpu_for_thread_locked(waiter->thread) : -1;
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
    int wake_cpu = -1;
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    if (thread->wait.reason == BLOCK_REASON_NONE
        && thread->state < THREAD_DYING) {
        thread->wait.reason = reason;
        thread->wait.deadline_ns = deadline_ns;
        sched_deadline_enqueue_locked(thread);
        if (thread == g_sched_deadline_head) {
            wake_cpu = sched_timer_wake_target_locked(deadline_ns);
        }
        sched_mark_blocked_locked(thread);
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    sched_wake_idle_cpu_if_needed(wake_cpu);
}

int scheduler_commit_current_block(NevaThread* thread) {
    if (!thread) return 0;
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    int must_switch = thread->state == THREAD_BLOCKED
        || thread->state == THREAD_STOPPED
        || thread->state >= THREAD_DYING;
    if (!must_switch && thread->state == THREAD_READY
        && cpulocal_current_thread() == thread) {
        sched_runq_remove_locked(thread);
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
    int wake_cpu = woke ? sched_pick_idle_cpu_for_thread_locked(t) : -1;
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    sched_finish_pager_wait_cancel(pager_waiter);
    sched_wake_idle_cpu_if_needed(wake_cpu);
}

// ============================================================================
// Timer Tick & Sleep Wakeup
// ============================================================================

#define SERVICE_TIMEOUT_BATCH_MAX 64U

typedef struct ServiceTimeoutBatch {
    NevaThread* threads[SERVICE_TIMEOUT_BATCH_MAX];
    BlockReason reasons[SERVICE_TIMEOUT_BATCH_MAX];
    uint32_t count;
} ServiceTimeoutBatch;

static int tick_expire_one_locked(NevaThread* thread,
                                  ServiceTimeoutBatch* batch) {
    switch (thread->wait.reason) {
    case BLOCK_REASON_SLEEP:
        sched_wait_cancel_locked(thread, NEVA_STATUS_OK, 1);
        return 1;
    case BLOCK_REASON_EVENT:
    case BLOCK_REASON_EVENT_ANY:
        audit_metric_add(AUDIT_METRIC_EVENT_WAKE_TIMED_OUT, 1);
        sched_wait_cancel_locked(thread, NEVA_STATUS_TIMED_OUT, 1);
        return 1;
    case BLOCK_REASON_FUTEX:
        sched_wait_cancel_locked(thread, NEVA_STATUS_TIMED_OUT, 1);
        return 1;
    case BLOCK_REASON_CHILD:
        sched_wait_cancel_locked(thread, NEVA_STATUS_TIMED_OUT, 1);
        return 1;
    case BLOCK_REASON_IPC_CALL:
    case BLOCK_REASON_IPC_ASYNC:
        if (thread->lifecycle_refs == UINT16_MAX) {
            return -1;
        }
        sched_deadline_unlink_locked(thread);
        thread->wait.deadline_ns = NEVA_DEADLINE_INFINITE;
        thread->lifecycle_refs++;
        batch->threads[batch->count] = thread;
        batch->reasons[batch->count] = thread->wait.reason;
        batch->count++;
        return 0;
    default:
        sched_deadline_unlink_locked(thread);
        return 0;
    }
}

static void tick_process_service_timeouts(const ServiceTimeoutBatch* batch) {
    int woke_any = 0;
    for (uint32_t i = 0; i < batch->count; i++) {
        NevaThread* thread = batch->threads[i];
        BlockReason reason = batch->reasons[i];
        int timed_out = service_wait_timed_out(thread, reason);
        int wake_cpu = -1;
        uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
        if (timed_out
            && (thread->state == THREAD_BLOCKED || thread->state == THREAD_STOPPED)
            && thread->wait.reason == reason) {
            sched_wait_cancel_locked(thread, NEVA_STATUS_TIMED_OUT, 1);
            wake_cpu = sched_pick_idle_cpu_locked();
            woke_any = 1;
        }
        if (thread->lifecycle_refs > 0) thread->lifecycle_refs--;
        spinlock_release(&g_sched_lock);
        spinlock_irq_restore(flags);
        sched_wake_idle_cpu_if_needed(wake_cpu);
    }
    if (woke_any) arch_cpu_send_event();
}

void scheduler_tick(void) {
    uint64_t now = timekeeping_monotonic_ns();
    while (1) {
        ServiceTimeoutBatch batch = { 0 };
        uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
        CpuLocal* cl = cpulocal_get();
        if (cl && g_sched_timer_cpu == (int)cl->cpu_id) {
            g_sched_timer_cpu = -1;
            g_sched_timer_deadline_ns = NEVA_DEADLINE_INFINITE;
        }

        uint32_t woke = 0U;
        int more = 0;
        // Deadlines are sorted and use the system-wide architectural counter, so
        // every local timer can service the head without scanning the thread table.
        while (g_sched_deadline_head && now >= g_sched_deadline_head->wait.deadline_ns) {
            if (batch.count >= SERVICE_TIMEOUT_BATCH_MAX) {
                more = 1;
                break;
            }
            int rc = tick_expire_one_locked(g_sched_deadline_head, &batch);
            if (rc < 0) {
                break;
            }
            if (rc > 0) {
                woke++;
            }
        }
        uint32_t wake_mask = (woke > 0U)
            ? sched_pick_idle_cpus_locked(woke) : 0U;
        spinlock_release(&g_sched_lock);
        spinlock_irq_restore(flags);
        if (woke > 0U) {
            arch_cpu_send_event();
            sched_wake_idle_cpus_if_needed(wake_mask);
        }
        tick_process_service_timeouts(&batch);
        if (!more) break;
    }
}

void scheduler_sleep_current(NevaThread* thread, uint64_t milliseconds) {
    if (!thread || milliseconds == 0) return;
    int wake_cpu = -1;
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    if (thread->wait.reason == BLOCK_REASON_NONE
        && thread->state < THREAD_DYING) {
        thread->wait.reason = BLOCK_REASON_SLEEP;
        uint64_t deadline_ns = timekeeping_deadline_after_ms_ns(milliseconds);
        thread->wait.deadline_ns = deadline_ns;
        sched_deadline_enqueue_locked(thread);
        if (thread == g_sched_deadline_head) {
            wake_cpu = sched_timer_wake_target_locked(deadline_ns);
        }
        sched_mark_blocked_locked(thread);
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    sched_wake_idle_cpu_if_needed(wake_cpu);
}

uint64_t scheduler_uptime_ms(void) {
    return timekeeping_uptime_ms();
}

uint64_t scheduler_uptime_ticks_get(void) {
    return timekeeping_uptime_ticks();
}
