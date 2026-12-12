#include "sched_internal.h"
#include "arch_cpu.h"
#include "audit_metrics.h"
#include "event.h"
#include "timekeeping.h"

static void event_enqueue_locked(NevaEvent* event, NevaThread* thread) {
    event_state_enqueue(event, thread);
}

static void event_any_enqueue_locked(NevaEvent* event, EventAnyWaiter* node,
                                     NevaThread* thread) {
    node->event = event;
    node->thread = thread;
    node->prev = event->any_tail;
    node->next = NULL;
    if (event->any_tail) event->any_tail->next = node;
    else event->any_head = node;
    event->any_tail = node;
}

void sched_event_any_unlink_locked(NevaThread* thread) {
    if (!thread) return;
    for (uint32_t i = 0; i < thread->event_any_count; i++) {
        EventAnyWaiter* node = &thread->event_any_waiters[i];
        NevaEvent* ev = node->event;
        if (ev) {
            if (node->prev) node->prev->next = node->next;
            else if (ev->any_head == node) ev->any_head = node->next;
            if (node->next) node->next->prev = node->prev;
            else if (ev->any_tail == node) ev->any_tail = node->prev;
        }
        node->event = NULL;
        node->thread = NULL;
        node->prev = NULL;
        node->next = NULL;
    }
    thread->event_any_count = 0;
}

static void event_complete_locked(NevaThread* thread, NevaStatus status) {
    if (!thread || thread->wait.reason != BLOCK_REASON_EVENT) return;
    event_state_unlink((NevaEvent*)thread->wait.source, thread);
    sched_deadline_unlink_locked(thread);
    if (thread->kernel_sp) {
        ((TrapFrame*)thread->kernel_sp)->x[0] = (uint64_t)(int64_t)status;
    }
    sched_wait_reset_locked(thread);
    sched_make_runnable_locked(thread);
}

static void event_complete_any_locked(NevaThread* thread, NevaStatus status) {
    if (!thread || thread->wait.reason != BLOCK_REASON_EVENT_ANY) return;
    sched_event_any_unlink_locked(thread);
    sched_deadline_unlink_locked(thread);
    if (thread->kernel_sp) {
        ((TrapFrame*)thread->kernel_sp)->x[0] = (uint64_t)(int64_t)status;
    }
    sched_wait_reset_locked(thread);
    sched_make_runnable_locked(thread);
}

NevaStatus scheduler_event_signal(NevaEvent* event, uint64_t count) {
    if (!event || count == 0) return NEVA_STATUS_INVALID_ARGUMENT;
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    if (event->destroyed) {
        spinlock_release(&g_sched_lock);
        spinlock_irq_restore(flags);
        return NEVA_STATUS_PEER_CLOSED;
    }

    uint64_t delivered = 0;
    NevaStatus prepared = event_state_prepare_signal(event, count, &delivered);
    if (prepared != NEVA_STATUS_OK) {
        uint64_t any_woke = 0;
        if (prepared == NEVA_STATUS_OVERFLOW) {
            while (event->any_head) {
                event_complete_any_locked(event->any_head->thread, NEVA_STATUS_OK);
                any_woke++;
            }
        }
        int wake_cpu = (any_woke > 0) ? sched_pick_idle_cpu_locked() : -1;
        spinlock_release(&g_sched_lock);
        spinlock_irq_restore(flags);
        if (any_woke > 0) {
            audit_metric_add(AUDIT_METRIC_EVENT_WAKE_SIGNALED, any_woke);
            arch_cpu_send_event();
            sched_wake_idle_cpu_if_needed(wake_cpu);
        }
        return prepared;
    }

    for (uint64_t i = 0; i < delivered; i++) {
        NevaThread* waiter = event->wait_head;
        event_complete_locked(waiter, NEVA_STATUS_OK);
    }
    uint64_t any_woke = 0;
    while (event->any_head) {
        event_complete_any_locked(event->any_head->thread, NEVA_STATUS_OK);
        if (event->counter > 0) event->counter--;
        any_woke++;
    }
    uint64_t total_woke = delivered + any_woke;
    int wake_cpu = (total_woke != 0) ? sched_pick_idle_cpu_locked() : -1;
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    audit_metric_add(AUDIT_METRIC_EVENT_WAKE_SIGNALED, total_woke);
    if (total_woke != 0) arch_cpu_send_event();
    sched_wake_idle_cpu_if_needed(wake_cpu);
    return NEVA_STATUS_OK;
}

NevaStatus scheduler_event_complete(NevaEvent* event, NevaStatus status) {
    if (!event || (status != NEVA_STATUS_OK && status != NEVA_STATUS_IO
                   && status != NEVA_STATUS_BUSY
                   && status != NEVA_STATUS_PEER_CLOSED
                   && status != NEVA_STATUS_PEER_RESTARTED
                   && status != NEVA_STATUS_CANCELLED)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    NevaStatus result = event_state_mark_completed(event, status);
    uint64_t woke = 0;
    while (result == NEVA_STATUS_OK && event->wait_head) {
        event_complete_locked(event->wait_head, status);
        woke++;
    }
    while (result == NEVA_STATUS_OK && event->any_head) {
        event_complete_any_locked(event->any_head->thread, status);
        woke++;
    }
    int wake_cpu = (woke > 0) ? sched_pick_idle_cpu_locked() : -1;
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    audit_metric_add(AUDIT_METRIC_EVENT_WAKE_COMPLETED, woke);
    if (woke) arch_cpu_send_event();
    sched_wake_idle_cpu_if_needed(wake_cpu);
    return result;
}

NevaStatus scheduler_event_wait(NevaEvent* event, NevaThread* thread,
                                uint64_t deadline_ns, uint32_t flags,
                                TrapFrame* frame, int* blocked_out) {
    if (!event || !thread || !frame || !blocked_out
        || (flags & ~EVENT_WAIT_FLAGS_MASK) != 0
        || ((flags & EVENT_WAIT_PEEK) && !(flags & EVENT_WAIT_NONBLOCK))) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }

    *blocked_out = 0;
    int timer_cpu = -1;
    uint64_t irq_state = spinlock_acquire_irqsave(&g_sched_lock);
    NevaStatus status;
    if (thread->state >= THREAD_DYING) {
        // A remote kill may win while the current CPU is entering this wait.
        // Preserve the terminal state and make the trap path switch away so
        // scheduler_switch() can perform the owning-CPU teardown.
        status = NEVA_STATUS_CANCELLED;
        *blocked_out = 1;
    } else if ((flags & EVENT_WAIT_SIGNAL_EPOCH)
               && frame->x[3] != thread->signals.delivery_epoch) {
        // An EL0 service-backed operation may have handled a signal between
        // its readiness query and this wait. Do not lose that interruption.
        status = NEVA_STATUS_INTERRUPTED;
    } else {
        status = flags & EVENT_WAIT_PEEK ? event_state_peek(event) : event_state_consume(event);
    }
    if (status == NEVA_STATUS_WOULD_BLOCK
        && (flags & EVENT_WAIT_NONBLOCK) != 0) {
        status = NEVA_STATUS_WOULD_BLOCK;
    } else if (status == NEVA_STATUS_WOULD_BLOCK
               && sched_deliverable_signal_locked(thread)) {
        status = NEVA_STATUS_INTERRUPTED;
        audit_metric_add(AUDIT_METRIC_EVENT_WAKE_INTERRUPTED, 1);
    } else if (status == NEVA_STATUS_WOULD_BLOCK
               && deadline_ns != NEVA_DEADLINE_INFINITE
               && timekeeping_monotonic_ns() >= deadline_ns) {
        status = NEVA_STATUS_TIMED_OUT;
    } else if (status == NEVA_STATUS_WOULD_BLOCK
               && thread->wait.reason != BLOCK_REASON_NONE) {
        status = NEVA_STATUS_BUSY;
    } else if (status == NEVA_STATUS_WOULD_BLOCK) {
        thread->wait.reason = BLOCK_REASON_EVENT;
        thread->wait.deadline_ns = deadline_ns;
        event_enqueue_locked(event, thread);
        sched_deadline_enqueue_locked(thread);
        if (thread == g_sched_deadline_head) {
            timer_cpu = sched_timer_wake_target_locked(deadline_ns);
        }
        sched_mark_blocked_locked(thread);
        *blocked_out = 1;
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(irq_state);
    sched_wake_idle_cpu_if_needed(timer_cpu);
    return status;
}

NevaStatus scheduler_event_wait_any(NevaEvent* const* events, uint32_t count,
                                    NevaThread* thread, uint64_t deadline_ns,
                                    uint32_t flags, TrapFrame* frame,
                                    int* blocked_out) {
    if (!events || count == 0 || count > NEVA_EVENT_WAIT_ANY_MAX
        || !thread || !frame || !blocked_out
        || (flags & ~EVENT_WAIT_FLAGS_MASK) != 0
        || ((flags & EVENT_WAIT_PEEK) && !(flags & EVENT_WAIT_NONBLOCK))) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }

    *blocked_out = 0;
    int timer_cpu = -1;
    uint64_t irq_state = spinlock_acquire_irqsave(&g_sched_lock);
    NevaStatus status = NEVA_STATUS_WOULD_BLOCK;
    if (thread->state >= THREAD_DYING) {
        status = NEVA_STATUS_CANCELLED;
        *blocked_out = 1;
    } else if ((flags & EVENT_WAIT_SIGNAL_EPOCH)
               && frame->x[4] != thread->signals.delivery_epoch) {
        status = NEVA_STATUS_INTERRUPTED;
    } else {
        NevaEvent* unique[NEVA_EVENT_WAIT_ANY_MAX];
        uint32_t ucount = 0;
        for (uint32_t i = 0; i < count; i++) {
            NevaEvent* ev = events[i];
            if (!ev) {
                status = NEVA_STATUS_INVALID_ARGUMENT;
                break;
            }
            int dup = 0;
            for (uint32_t j = 0; j < ucount; j++) {
                if (unique[j] == ev) {
                    dup = 1;
                    break;
                }
            }
            if (!dup) unique[ucount++] = ev;
        }
        if (status == NEVA_STATUS_WOULD_BLOCK) {
            for (uint32_t i = 0; i < ucount; i++) {
                NevaStatus st = (flags & EVENT_WAIT_PEEK)
                    ? event_state_peek(unique[i])
                    : event_state_consume(unique[i]);
                if (st != NEVA_STATUS_WOULD_BLOCK) {
                    status = st;
                    break;
                }
            }
        }
        if (status == NEVA_STATUS_WOULD_BLOCK
            && (flags & EVENT_WAIT_NONBLOCK) != 0) {
            status = NEVA_STATUS_WOULD_BLOCK;
        } else if (status == NEVA_STATUS_WOULD_BLOCK
                   && sched_deliverable_signal_locked(thread)) {
            status = NEVA_STATUS_INTERRUPTED;
            audit_metric_add(AUDIT_METRIC_EVENT_WAKE_INTERRUPTED, 1);
        } else if (status == NEVA_STATUS_WOULD_BLOCK
                   && deadline_ns != NEVA_DEADLINE_INFINITE
                   && timekeeping_monotonic_ns() >= deadline_ns) {
            status = NEVA_STATUS_TIMED_OUT;
        } else if (status == NEVA_STATUS_WOULD_BLOCK
                   && (thread->wait.reason != BLOCK_REASON_NONE
                       || thread->event_any_count != 0)) {
            status = NEVA_STATUS_BUSY;
        } else if (status == NEVA_STATUS_WOULD_BLOCK) {
            thread->wait.reason = BLOCK_REASON_EVENT_ANY;
            thread->wait.deadline_ns = deadline_ns;
            thread->event_any_count = ucount;
            for (uint32_t i = 0; i < ucount; i++) {
                event_any_enqueue_locked(
                    unique[i], &thread->event_any_waiters[i], thread);
            }
            sched_deadline_enqueue_locked(thread);
            if (thread == g_sched_deadline_head) {
                timer_cpu = sched_timer_wake_target_locked(deadline_ns);
            }
            sched_mark_blocked_locked(thread);
            *blocked_out = 1;
        }
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(irq_state);
    sched_wake_idle_cpu_if_needed(timer_cpu);
    return status;
}

void scheduler_event_destroy(NevaEvent* event) {
    if (!event) return;
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    event_state_mark_destroyed(event);
    uint64_t woke = 0;
    while (event->wait_head) {
        event_complete_locked(event->wait_head, NEVA_STATUS_PEER_CLOSED);
        woke++;
    }
    while (event->any_head) {
        event_complete_any_locked(event->any_head->thread, NEVA_STATUS_PEER_CLOSED);
        woke++;
    }
    int wake_cpu = (woke > 0) ? sched_pick_idle_cpu_locked() : -1;
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    audit_metric_add(AUDIT_METRIC_EVENT_WAKE_REVOKED, woke);
    if (woke) arch_cpu_send_event();
    sched_wake_idle_cpu_if_needed(wake_cpu);
}

void scheduler_event_capability_removed(NevaEvent* event,
                                        uint32_t holder_pid) {
    if (!event || holder_pid == 0) return;
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    for (NevaThread* waiter = event->wait_head; waiter;
         waiter = waiter->wait.queue_next) {
        if (waiter->id == holder_pid) {
            event_complete_locked(waiter, NEVA_STATUS_PEER_CLOSED);
            int wake_cpu = sched_pick_idle_cpu_locked();
            spinlock_release(&g_sched_lock);
            spinlock_irq_restore(flags);
            audit_metric_add(AUDIT_METRIC_EVENT_WAKE_REVOKED, 1);
            arch_cpu_send_event();
            sched_wake_idle_cpu_if_needed(wake_cpu);
            return;
        }
    }
    for (EventAnyWaiter* waiter = event->any_head; waiter;
         waiter = waiter->next) {
        if (waiter->thread && waiter->thread->id == holder_pid) {
            event_complete_any_locked(waiter->thread, NEVA_STATUS_PEER_CLOSED);
            int wake_cpu = sched_pick_idle_cpu_locked();
            spinlock_release(&g_sched_lock);
            spinlock_irq_restore(flags);
            audit_metric_add(AUDIT_METRIC_EVENT_WAKE_REVOKED, 1);
            arch_cpu_send_event();
            sched_wake_idle_cpu_if_needed(wake_cpu);
            return;
        }
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
}
