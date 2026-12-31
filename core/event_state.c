#include "event.h"

#include <stddef.h>

NevaStatus event_state_peek(const NevaEvent* event) {
    if (!event) return NEVA_STATUS_INVALID_ARGUMENT;
    if (event->completed) return event->completion_status;
    if (event->destroyed) return NEVA_STATUS_PEER_CLOSED;
    if (event->counter == 0) return NEVA_STATUS_WOULD_BLOCK;
    return NEVA_STATUS_OK;
}

NevaStatus event_state_consume(NevaEvent* event) {
    NevaStatus status = event_state_peek(event);
    if (status == NEVA_STATUS_OK && !event->completed) event->counter--;
    return status;
}

NevaStatus event_state_prepare_signal(NevaEvent* event, uint64_t count,
                                      uint64_t* wake_count) {
    if (!event || !wake_count || count == 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    *wake_count = 0;
    if (event->destroyed) return NEVA_STATUS_PEER_CLOSED;

    uint64_t waiter_count = event->wait_count;
    if (__builtin_expect(waiter_count == 0U && event->wait_head != NULL, 0)) {
        for (NevaThread* waiter = event->wait_head; waiter;
             waiter = waiter->wait.queue_next) {
            waiter_count++;
        }
    }
    uint64_t delivered = count < waiter_count ? count : waiter_count;
    uint64_t remainder = count - delivered;
    if (remainder > event->maximum - event->counter) {
        return NEVA_STATUS_OVERFLOW;
    }
    event->counter += remainder;
    *wake_count = delivered;
    return NEVA_STATUS_OK;
}

void event_state_enqueue(NevaEvent* event, NevaThread* thread) {
    if (!event || !thread) return;
    thread->wait.source = event;
    thread->wait.queue_previous = event->wait_tail;
    thread->wait.queue_next = NULL;
    if (event->wait_tail) event->wait_tail->wait.queue_next = thread;
    else event->wait_head = thread;
    event->wait_tail = thread;
    event->wait_count++;
}

void event_state_unlink(NevaEvent* event, NevaThread* thread) {
    if (!event || !thread || thread->wait.source != event) return;
    NevaThread* previous = thread->wait.queue_previous;
    NevaThread* next = thread->wait.queue_next;
    int linked = (previous != NULL) || (next != NULL)
        || (event->wait_head == thread) || (event->wait_tail == thread);
    if (previous) previous->wait.queue_next = next;
    else if (event->wait_head == thread) event->wait_head = next;
    if (next) next->wait.queue_previous = previous;
    else if (event->wait_tail == thread) event->wait_tail = previous;
    thread->wait.queue_previous = NULL;
    thread->wait.queue_next = NULL;
    if (linked && event->wait_count > 0U) event->wait_count--;
}

void event_state_mark_destroyed(NevaEvent* event) {
    if (event) event->destroyed = 1;
}

NevaStatus event_state_mark_completed(NevaEvent* event, NevaStatus status) {
    if (!event || (status != NEVA_STATUS_OK && status != NEVA_STATUS_IO
                   && status != NEVA_STATUS_BUSY
                   && status != NEVA_STATUS_PEER_CLOSED
                   && status != NEVA_STATUS_PEER_RESTARTED
                   && status != NEVA_STATUS_CANCELLED)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (event->destroyed) return NEVA_STATUS_STALE;
    event->completion_status = status;
    event->completed = 1;
    event->destroyed = 1;
    return NEVA_STATUS_OK;
}
