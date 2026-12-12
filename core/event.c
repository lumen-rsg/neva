#include "event.h"

#include <stddef.h>

extern void* kmalloc(size_t size);
extern void kfree(void* pointer);

static void event_destroy_object(NevaObject* object) {
    NevaEvent* event = (NevaEvent*)object;
    scheduler_event_destroy(event);
    kfree(event);
}

static const INevaObjectVTable event_vtable = {
    .destroy = event_destroy_object,
    .get_type = NULL,
    .rpc = NULL,
};

NevaEvent* event_create(uint64_t initial_count, uint64_t maximum_count) {
    if (maximum_count == 0 || initial_count > maximum_count) return NULL;

    NevaEvent* event = (NevaEvent*)kmalloc(sizeof(NevaEvent));
    if (!event) return NULL;

    object_init_typed(&event->base, &event_vtable, NEVA_OBJECT_EVENT);
    event->counter = initial_count;
    event->maximum = maximum_count;
    event->wait_head = NULL;
    event->wait_tail = NULL;
    event->any_head = NULL;
    event->any_tail = NULL;
    event->completion_status = NEVA_STATUS_OK;
    event->destroyed = 0;
    event->completed = 0;
    return event;
}

NevaStatus event_signal(NevaEvent* event, uint64_t count) {
    if (!event || count == 0) return NEVA_STATUS_INVALID_ARGUMENT;
    return scheduler_event_signal(event, count);
}

NevaStatus event_complete(NevaEvent* event, NevaStatus status) {
    if (!event || (status != NEVA_STATUS_OK && status != NEVA_STATUS_IO
                   && status != NEVA_STATUS_BUSY
                   && status != NEVA_STATUS_PEER_CLOSED
                   && status != NEVA_STATUS_PEER_RESTARTED
                   && status != NEVA_STATUS_CANCELLED)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    return scheduler_event_complete(event, status);
}

NevaStatus event_wait(NevaEvent* event, NevaThread* thread,
                      uint64_t deadline_ns, uint32_t flags,
                      TrapFrame* frame, int* blocked_out) {
    if (!event || !thread || !frame || !blocked_out
        || (flags & ~EVENT_WAIT_FLAGS_MASK) != 0
        || ((flags & EVENT_WAIT_PEEK) && !(flags & EVENT_WAIT_NONBLOCK))) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    return scheduler_event_wait(event, thread, deadline_ns, flags, frame,
                                blocked_out);
}

NevaStatus event_wait_any(NevaEvent* const* events, uint32_t count,
                          NevaThread* thread, uint64_t deadline_ns,
                          uint32_t flags, TrapFrame* frame, int* blocked_out) {
    if (!events || count == 0 || count > NEVA_EVENT_WAIT_ANY_MAX
        || !thread || !frame || !blocked_out
        || (flags & ~EVENT_WAIT_FLAGS_MASK) != 0
        || ((flags & EVENT_WAIT_PEEK) && !(flags & EVENT_WAIT_NONBLOCK))) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    for (uint32_t i = 0; i < count; i++) {
        if (!events[i]) return NEVA_STATUS_INVALID_ARGUMENT;
    }
    return scheduler_event_wait_any(
        events, count, thread, deadline_ns, flags, frame, blocked_out);
}

void event_capability_removed(NevaEvent* event, uint32_t holder_pid) {
    if (!event || holder_pid == 0) return;
    scheduler_event_capability_removed(event, holder_pid);
}
