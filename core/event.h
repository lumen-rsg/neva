#pragma once

#include <stdint.h>

#include "object.h"
#include "thread.h"

typedef struct NevaEvent {
    NevaObject base;
    uint64_t counter;
    uint64_t maximum;
    NevaThread* wait_head;
    NevaThread* wait_tail;
    EventAnyWaiter* any_head;
    EventAnyWaiter* any_tail;
    NevaStatus completion_status;
    uint8_t destroyed;
    uint8_t completed;
} NevaEvent;

NevaEvent* event_create(uint64_t initial_count, uint64_t maximum_count);
NevaStatus event_signal(NevaEvent* event, uint64_t count);
NevaStatus event_complete(NevaEvent* event, NevaStatus status);
NevaStatus event_wait(NevaEvent* event, NevaThread* thread,
                      uint64_t deadline_ns, uint32_t flags,
                      TrapFrame* frame, int* blocked_out);
NevaStatus event_wait_any(NevaEvent* const* events, uint32_t count,
                          NevaThread* thread, uint64_t deadline_ns,
                          uint32_t flags, TrapFrame* frame, int* blocked_out);

// Capability removal is distinct from object death: revoking one process's
// handle must terminate only that process's pending wait.
void event_capability_removed(NevaEvent* event, uint32_t holder_pid);

// Counter and intrusive-queue primitives require caller-provided locking. The
// scheduler uses its global lock; host tests exercise the same transitions.
NevaStatus event_state_consume(NevaEvent* event);
NevaStatus event_state_peek(const NevaEvent* event);
NevaStatus event_state_prepare_signal(NevaEvent* event, uint64_t count,
                                      uint64_t* wake_count);
void event_state_enqueue(NevaEvent* event, NevaThread* thread);
void event_state_unlink(NevaEvent* event, NevaThread* thread);
void event_state_mark_destroyed(NevaEvent* event);
NevaStatus event_state_mark_completed(NevaEvent* event, NevaStatus status);

// Scheduler-owned operations. All queue and wake transitions are serialized by
// the scheduler lock rather than an event-local lock.
NevaStatus scheduler_event_signal(NevaEvent* event, uint64_t count);
NevaStatus scheduler_event_complete(NevaEvent* event, NevaStatus status);
NevaStatus scheduler_event_wait(NevaEvent* event, NevaThread* thread,
                                uint64_t deadline_ns, uint32_t flags,
                                TrapFrame* frame, int* blocked_out);
NevaStatus scheduler_event_wait_any(NevaEvent* const* events, uint32_t count,
                                    NevaThread* thread, uint64_t deadline_ns,
                                    uint32_t flags, TrapFrame* frame,
                                    int* blocked_out);
void sched_event_any_unlink_locked(NevaThread* thread);
void scheduler_event_destroy(NevaEvent* event);
void scheduler_event_capability_removed(NevaEvent* event,
                                        uint32_t holder_pid);
