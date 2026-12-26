#include "pager_wait.h"

#ifndef NEVA_HOST_TEST
#include "debug.h"
#endif
#include "pager_request.h"
#include "thread.h"

static void reset_wait_record(NevaThread* thread) {
    thread->wait.reason = BLOCK_REASON_NONE;
    thread->wait.source = NULL;
    thread->wait.queue_previous = NULL;
    thread->wait.queue_next = NULL;
    thread->wait.deadline_previous = NULL;
    thread->wait.deadline_next = NULL;
    thread->wait.deadline_ns = NEVA_DEADLINE_INFINITE;
    thread->wait.child_selector = 0;
    thread->wait.child_options = 0;
    thread->wait.child_selector_type = 0;
    thread->wait.child_selector_generation = 0;
    thread->wait.child_selector_id = 0;
}

NevaStatus pager_wait_state_begin(PagerRequestWaiter* waiter) {
    if (!waiter || !waiter->thread) return NEVA_STATUS_INVALID_ARGUMENT;
    NevaThread* thread = waiter->thread;
    if (thread->state >= THREAD_DYING) return NEVA_STATUS_CANCELLED;
    if (thread->wait.reason != BLOCK_REASON_NONE) return NEVA_STATUS_BUSY;
    NevaStatus status = pager_request_waiter_pin(waiter);
    if (status != NEVA_STATUS_OK) return status;
    thread->wait.reason = BLOCK_REASON_PAGER;
    thread->wait.source = waiter;
    thread->wait.deadline_ns = NEVA_DEADLINE_INFINITE;
    if (thread->state == THREAD_STOPPED) {
        thread->stop_resume_state = THREAD_BLOCKED;
    } else {
        thread->state = THREAD_BLOCKED;
    }
    return NEVA_STATUS_OK;
}

PagerRequestWaiter* pager_wait_state_cancel(NevaThread* thread,
                                            int make_runnable) {
    if (!thread || thread->wait.reason != BLOCK_REASON_PAGER
        || !thread->wait.source) {
        return NULL;
    }
    PagerRequestWaiter* waiter = (PagerRequestWaiter*)thread->wait.source;
    // Clearing the record transfers its scheduler-owned reference to the
    // deferred cancellation path; terminal completion cannot release it.
    reset_wait_record(thread);
    if (make_runnable) {
        if (thread->state == THREAD_BLOCKED) {
            thread->state = THREAD_READY;
        } else if (thread->state == THREAD_STOPPED) {
            thread->stop_resume_state = THREAD_READY;
        }
    }
    return waiter;
}

NevaStatus pager_wait_state_complete(PagerRequestWaiter* waiter,
                                     NevaStatus terminal_status) {
    if (!waiter || !waiter->thread) return NEVA_STATUS_INVALID_ARGUMENT;
    NevaThread* thread = waiter->thread;
    if (thread->wait.reason != BLOCK_REASON_PAGER
        || thread->wait.source != waiter) {
        return NEVA_STATUS_STALE;
    }
    reset_wait_record(thread);
    if (thread->state == THREAD_BLOCKED) {
        thread->state = THREAD_READY;
    } else if (thread->state == THREAD_STOPPED) {
        thread->stop_resume_state = THREAD_READY;
    }
    if (terminal_status != NEVA_STATUS_OK) {
#ifndef NEVA_HOST_TEST
        LOG_ERROR_U("PAGER_WAIT: SIGBUS status=", (uint64_t)(int64_t)terminal_status);
#endif
        thread->signals.pending |= (1U << SIGBUS);
        thread->signals.synchronous |= (1U << SIGBUS);
    }
    return NEVA_STATUS_OK;
}
