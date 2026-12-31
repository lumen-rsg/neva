#include "sched_internal.h"
#include "arch_cpu.h"
#include "audit_metrics.h"
#include "event.h"
#include "timekeeping.h"

// All event queue state is protected by g_event_lock (Level 2), decoupling
// event wait/signal/complete completely from g_sched_lock (Level 1) (NV-C01).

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

// Caller holds g_event_lock (Level 2).
static void event_complete_event_locked(NevaThread* thread, NevaStatus status,
                                        uint64_t* now_ns_cache) {
    if (!thread) return;
    spinlock_acquire(&thread->state_lock);
    if (thread->wait.reason == BLOCK_REASON_EVENT) {
        event_state_unlink((NevaEvent*)thread->wait.source, thread);
        sched_deadline_unlink_state_locked(thread);
        if (thread->kernel_sp) {
            ((TrapFrame*)thread->kernel_sp)->x[0] = (uint64_t)(int64_t)status;
        }
        sched_wait_reset_state_locked(thread);
        if (*now_ns_cache == 0ULL && thread->priority == THREAD_PRIORITY_LOW) {
            *now_ns_cache = timekeeping_monotonic_ns();
        }
        sched_make_runnable_state_locked(thread, *now_ns_cache);
    }
    spinlock_release(&thread->state_lock);
}

// Caller holds g_event_lock (Level 2).
static void event_complete_any_event_locked(EventAnyWaiter* node,
                                            NevaStatus status,
                                            uint64_t* now_ns_cache) {
    if (!node || !node->thread) return;
    NevaThread* thread = node->thread;
    uint32_t wake_idx = node->orig_index;
    uint64_t wake_mask = node->orig_mask;
    spinlock_acquire(&thread->state_lock);
    if (thread->wait.reason == BLOCK_REASON_EVENT_ANY) {
        uint8_t want_ext = thread->event_any_want_ext;
        thread->event_any_want_ext = 0U;
        sched_event_any_unlink_locked(thread);
        sched_deadline_unlink_state_locked(thread);
        if (thread->kernel_sp) {
            TrapFrame* tf = (TrapFrame*)thread->kernel_sp;
            tf->x[0] = (uint64_t)(int64_t)status;
            if (want_ext) {
                tf->x[1] = wake_idx;
                tf->x[2] = wake_mask;
            }
        }
        sched_wait_reset_state_locked(thread);
        if (*now_ns_cache == 0ULL && thread->priority == THREAD_PRIORITY_LOW) {
            *now_ns_cache = timekeeping_monotonic_ns();
        }
        sched_make_runnable_state_locked(thread, *now_ns_cache);
    }
    spinlock_release(&thread->state_lock);
}

// Cancel an event or event_any waiter. Caller holds g_event_lock (Level 2).
// Returns 1 if woken and made runnable, else 0.
int sched_event_cancel_waiter_event_locked(NevaThread* thread,
                                           NevaStatus status,
                                           int make_runnable,
                                           uint64_t expected_deadline_ns) {
    if (!thread) return 0;
    int woke = 0;
    spinlock_acquire(&thread->state_lock);
    BlockReason reason = thread->wait.reason;
    if ((reason == BLOCK_REASON_EVENT || reason == BLOCK_REASON_EVENT_ANY)
        && (expected_deadline_ns == NEVA_DEADLINE_INFINITE
            || (thread->wait.deadline_ns == expected_deadline_ns
                && __atomic_load_n(&thread->wait.deadline_heap_slot,
                                   __ATOMIC_ACQUIRE) == 0U))) {
        uint8_t want_ext = 0U;
        if (reason == BLOCK_REASON_EVENT) {
            event_state_unlink((NevaEvent*)thread->wait.source, thread);
        } else {
            want_ext = thread->event_any_want_ext;
            thread->event_any_want_ext = 0U;
            sched_event_any_unlink_locked(thread);
        }
        sched_deadline_unlink_state_locked(thread);
        if (thread->kernel_sp) {
            TrapFrame* tf = (TrapFrame*)thread->kernel_sp;
            tf->x[0] = (uint64_t)(int64_t)status;
            if (want_ext) {
                tf->x[1] = NEVA_EVENT_INDEX_NONE;
                tf->x[2] = 0U;
            }
        }
        sched_wait_reset_state_locked(thread);
        if (make_runnable) {
            uint64_t now_ns = (thread->priority == THREAD_PRIORITY_LOW)
                ? timekeeping_monotonic_ns() : 0ULL;
            sched_make_runnable_state_locked(thread, now_ns);
            if (thread->state == THREAD_READY) woke = 1;
        }
    }
    spinlock_release(&thread->state_lock);
    return woke;
}

NevaStatus scheduler_event_signal(NevaEvent* event, uint64_t count) {
    if (!event || count == 0) return NEVA_STATUS_INVALID_ARGUMENT;
    uint64_t flags = spinlock_acquire_irqsave(&g_event_lock);
    if (event->destroyed) {
        spinlock_release(&g_event_lock);
        spinlock_irq_restore(flags);
        return NEVA_STATUS_PEER_CLOSED;
    }

    uint64_t delivered = 0;
    NevaStatus prepared = event_state_prepare_signal(event, count, &delivered);
    if (prepared != NEVA_STATUS_OK) {
        spinlock_release(&g_event_lock);
        spinlock_irq_restore(flags);
        return prepared;
    }

    uint64_t now_ns = 0ULL;
    for (uint64_t i = 0; i < delivered; i++) {
        NevaThread* waiter = event->wait_head;
        event_complete_event_locked(waiter, NEVA_STATUS_OK, &now_ns);
    }
    uint64_t any_woke = 0;
    while (event->any_head) {
        event_complete_any_event_locked(event->any_head, NEVA_STATUS_OK, &now_ns);
        if (event->counter > 0) event->counter--;
        any_woke++;
    }
    spinlock_release(&g_event_lock);
    spinlock_irq_restore(flags);

    uint64_t total_woke = delivered + any_woke;
    audit_metric_add(AUDIT_METRIC_EVENT_WAKE_SIGNALED, total_woke);
    if (total_woke != 0) {
        uint32_t wake_count = total_woke > 32U ? 32U : (uint32_t)total_woke;
        uint32_t wake_mask = sched_pick_idle_cpus(wake_count);
        sched_wake_idle_cpus_if_needed(wake_mask);
    }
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
    uint64_t flags = spinlock_acquire_irqsave(&g_event_lock);
    NevaStatus result = event_state_mark_completed(event, status);
    uint64_t woke = 0;
    uint64_t now_ns = 0ULL;
    while (result == NEVA_STATUS_OK && event->wait_head) {
        event_complete_event_locked(event->wait_head, status, &now_ns);
        woke++;
    }
    while (result == NEVA_STATUS_OK && event->any_head) {
        event_complete_any_event_locked(event->any_head, status, &now_ns);
        woke++;
    }
    spinlock_release(&g_event_lock);
    spinlock_irq_restore(flags);

    audit_metric_add(AUDIT_METRIC_EVENT_WAKE_COMPLETED, woke);
    if (woke) {
        uint32_t wake_count = woke > 32U ? 32U : (uint32_t)woke;
        uint32_t wake_mask = sched_pick_idle_cpus(wake_count);
        sched_wake_idle_cpus_if_needed(wake_mask);
    }
    return result;
}

NevaStatus scheduler_event_wait_epoch(NevaEvent* event, NevaThread* thread,
                                      uint64_t deadline_ns, uint32_t flags,
                                      uint64_t signal_epoch, TrapFrame* frame,
                                      int* blocked_out) {
    if (!event || !thread || !frame || !blocked_out
        || (flags & ~EVENT_WAIT_FLAGS_MASK) != 0
        || ((flags & EVENT_WAIT_PEEK) && !(flags & EVENT_WAIT_NONBLOCK))) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }

    *blocked_out = 0;
    uint64_t irq_state = spinlock_acquire_irqsave(&g_event_lock);
    spinlock_acquire(&thread->state_lock);
    NevaStatus status;
    if (thread->state >= THREAD_DYING) {
        status = NEVA_STATUS_CANCELLED;
        *blocked_out = 1;
    } else if ((flags & EVENT_WAIT_SIGNAL_EPOCH)
               && signal_epoch != thread->signals.delivery_epoch) {
        status = NEVA_STATUS_INTERRUPTED;
    } else {
        status = (flags & EVENT_WAIT_PEEK)
            ? event_state_peek(event) : event_state_consume(event);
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
        thread->kernel_sp = (uint64_t)frame;
        thread->wait.reason = BLOCK_REASON_EVENT;
        thread->wait.deadline_ns = deadline_ns;
        event_enqueue_locked(event, thread);
        sched_deadline_enqueue_state_locked(thread);
        sched_mark_blocked_state_locked(thread);
        *blocked_out = 1;
    }
    spinlock_release(&thread->state_lock);
    spinlock_release(&g_event_lock);
    spinlock_irq_restore(irq_state);
    return status;
}

NevaStatus scheduler_event_wait(NevaEvent* event, NevaThread* thread,
                                uint64_t deadline_ns, uint32_t flags,
                                TrapFrame* frame, int* blocked_out) {
    if (!frame) return NEVA_STATUS_INVALID_ARGUMENT;
    return scheduler_event_wait_epoch(event, thread, deadline_ns, flags,
                                      frame->x[3], frame, blocked_out);
}

NevaStatus scheduler_event_wait_any_ex(NevaEvent* const* events, uint32_t count,
                                       NevaThread* thread, uint64_t deadline_ns,
                                       uint32_t flags, TrapFrame* frame,
                                       int* blocked_out,
                                       uint32_t* ready_index_out,
                                       uint64_t* ready_mask_out) {
    if (ready_index_out) *ready_index_out = NEVA_EVENT_INDEX_NONE;
    if (ready_mask_out) *ready_mask_out = 0U;
    if (!events || count == 0 || count > NEVA_EVENT_WAIT_ANY_MAX
        || !thread || !frame || !blocked_out
        || (flags & ~EVENT_WAIT_FLAGS_MASK) != 0
        || ((flags & EVENT_WAIT_PEEK) && !(flags & EVENT_WAIT_NONBLOCK))) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }

    int want_ext = (ready_index_out != NULL || ready_mask_out != NULL);

    // Deduplicate and validate event pointers outside g_event_lock while
    // preserving original index and duplicate bitmask for each unique event.
    NevaEvent* unique[NEVA_EVENT_WAIT_ANY_MAX];
    uint32_t orig_index[NEVA_EVENT_WAIT_ANY_MAX];
    uint64_t orig_mask[NEVA_EVENT_WAIT_ANY_MAX];
    uint32_t ucount = 0;
    for (uint32_t i = 0; i < count; i++) {
        NevaEvent* ev = events[i];
        if (!ev) return NEVA_STATUS_INVALID_ARGUMENT;
        int found = -1;
        for (uint32_t j = 0; j < ucount; j++) {
            if (unique[j] == ev) {
                found = (int)j;
                break;
            }
        }
        if (found >= 0) {
            orig_mask[found] |= (1ULL << i);
        } else {
            unique[ucount] = ev;
            orig_index[ucount] = i;
            orig_mask[ucount] = (1ULL << i);
            ucount++;
        }
    }

    *blocked_out = 0;
    uint64_t irq_state = spinlock_acquire_irqsave(&g_event_lock);
    spinlock_acquire(&thread->state_lock);
    NevaStatus status = NEVA_STATUS_WOULD_BLOCK;
    if (thread->state >= THREAD_DYING) {
        status = NEVA_STATUS_CANCELLED;
        *blocked_out = 1;
    } else if ((flags & EVENT_WAIT_SIGNAL_EPOCH)
               && frame->x[4] != thread->signals.delivery_epoch) {
        status = NEVA_STATUS_INTERRUPTED;
    } else {
        for (uint32_t i = 0; i < ucount; i++) {
            NevaStatus st = (flags & EVENT_WAIT_PEEK)
                ? event_state_peek(unique[i])
                : event_state_consume(unique[i]);
            if (st != NEVA_STATUS_WOULD_BLOCK) {
                status = st;
                if (want_ext) {
                    uint32_t ridx = orig_index[i];
                    uint64_t rmask = orig_mask[i];
                    for (uint32_t k = i + 1U; k < ucount; k++) {
                        if (event_state_peek(unique[k])
                            != NEVA_STATUS_WOULD_BLOCK) {
                            rmask |= orig_mask[k];
                        }
                    }
                    frame->x[1] = ridx;
                    frame->x[2] = rmask;
                    if (ready_index_out) *ready_index_out = ridx;
                    if (ready_mask_out) *ready_mask_out = rmask;
                }
                break;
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
            thread->kernel_sp = (uint64_t)frame;
            thread->wait.reason = BLOCK_REASON_EVENT_ANY;
            thread->wait.deadline_ns = deadline_ns;
            thread->event_any_count = ucount;
            thread->event_any_want_ext = (uint8_t)(want_ext ? 1U : 0U);
            for (uint32_t i = 0; i < ucount; i++) {
                thread->event_any_waiters[i].orig_index = orig_index[i];
                thread->event_any_waiters[i].orig_mask = orig_mask[i];
                event_any_enqueue_locked(
                    unique[i], &thread->event_any_waiters[i], thread);
            }
            sched_deadline_enqueue_state_locked(thread);
            sched_mark_blocked_state_locked(thread);
            *blocked_out = 1;
        }
    }
    if (want_ext && !*blocked_out
        && (status == NEVA_STATUS_WOULD_BLOCK
            || status == NEVA_STATUS_INTERRUPTED
            || status == NEVA_STATUS_TIMED_OUT
            || status == NEVA_STATUS_BUSY
            || status == NEVA_STATUS_INVALID_ARGUMENT)) {
        frame->x[1] = NEVA_EVENT_INDEX_NONE;
        frame->x[2] = 0U;
    }
    spinlock_release(&thread->state_lock);
    spinlock_release(&g_event_lock);
    spinlock_irq_restore(irq_state);
    return status;
}

NevaStatus scheduler_event_wait_any(NevaEvent* const* events, uint32_t count,
                                    NevaThread* thread, uint64_t deadline_ns,
                                    uint32_t flags, TrapFrame* frame,
                                    int* blocked_out) {
    return scheduler_event_wait_any_ex(
        events, count, thread, deadline_ns, flags, frame, blocked_out,
        NULL, NULL);
}

void scheduler_event_destroy(NevaEvent* event) {
    if (!event) return;
    uint64_t flags = spinlock_acquire_irqsave(&g_event_lock);
    event_state_mark_destroyed(event);
    uint64_t woke = 0;
    uint64_t now_ns = 0ULL;
    while (event->wait_head) {
        event_complete_event_locked(event->wait_head, NEVA_STATUS_PEER_CLOSED, &now_ns);
        woke++;
    }
    while (event->any_head) {
        event_complete_any_event_locked(event->any_head,
                                        NEVA_STATUS_PEER_CLOSED, &now_ns);
        woke++;
    }
    spinlock_release(&g_event_lock);
    spinlock_irq_restore(flags);

    audit_metric_add(AUDIT_METRIC_EVENT_WAKE_REVOKED, woke);
    if (woke) {
        uint32_t wake_count = woke > 32U ? 32U : (uint32_t)woke;
        uint32_t wake_mask = sched_pick_idle_cpus(wake_count);
        sched_wake_idle_cpus_if_needed(wake_mask);
    }
}

void scheduler_event_capability_removed(NevaEvent* event,
                                        uint32_t holder_pid) {
    if (!event || holder_pid == 0) return;
    uint64_t flags = spinlock_acquire_irqsave(&g_event_lock);
    uint64_t woke = 0;
    uint64_t now_ns = 0ULL;
    NevaThread* waiter = event->wait_head;
    while (waiter) {
        NevaThread* next = waiter->wait.queue_next;
        if (waiter->tgid == holder_pid || waiter->id == holder_pid) {
            event_complete_event_locked(waiter, NEVA_STATUS_PEER_CLOSED, &now_ns);
            woke++;
        }
        waiter = next;
    }
    EventAnyWaiter* any_waiter = event->any_head;
    while (any_waiter) {
        EventAnyWaiter* next = any_waiter->next;
        NevaThread* thread = any_waiter->thread;
        if (thread && (thread->tgid == holder_pid || thread->id == holder_pid)) {
            event_complete_any_event_locked(any_waiter, NEVA_STATUS_PEER_CLOSED, &now_ns);
            woke++;
        }
        any_waiter = next;
    }
    spinlock_release(&g_event_lock);
    spinlock_irq_restore(flags);

    if (woke > 0) {
        audit_metric_add(AUDIT_METRIC_EVENT_WAKE_REVOKED, woke);
        uint32_t wake_count = woke > 32U ? 32U : (uint32_t)woke;
        uint32_t wake_mask = sched_pick_idle_cpus(wake_count);
        sched_wake_idle_cpus_if_needed(wake_mask);
    }
}
