#pragma once

#include <stdint.h>

#include "object.h"
#include "spinlock.h"
#include "thread.h"

struct NevaWaitSet;
struct NevaWaitSetEntry;

typedef struct NevaEvent {
    NevaObject base;
    uint64_t counter;
    uint64_t maximum;
    NevaThread* wait_head;
    NevaThread* wait_tail;
    EventAnyWaiter* any_head;
    EventAnyWaiter* any_tail;
    struct NevaWaitSetEntry* waitset_head;
    uint32_t wait_count;
    NevaStatus completion_status;
    uint8_t destroyed;
    uint8_t completed;
} NevaEvent;

typedef struct NevaWaitSetEntry {
    struct NevaWaitSet* set;
    NevaEvent* event;
    uint64_t key;
    uint64_t generation;
    uint32_t flags;
    NevaStatus ready_status;
    uint8_t active;
    uint8_t ready;
    struct NevaWaitSetEntry* event_prev;
    struct NevaWaitSetEntry* event_next;
    struct NevaWaitSetEntry* ready_prev;
    struct NevaWaitSetEntry* ready_next;
} NevaWaitSetEntry;

// Internal persistent WaitSet kernel object (NV-H17) ready for Perf Wave 2
// epoll/kqueue-style syscall wiring without per-wait handle-array copies.
typedef struct NevaWaitSet {
    NevaObject base;
    SpinLock lock;
    NevaEvent* wakeup_event;
    NevaWaitSetEntry* ready_head;
    NevaWaitSetEntry* ready_tail;
    NevaWaitSetEntry* entries;
    uint32_t capacity;
    uint32_t entry_count;
    uint32_t ready_count;
    uint8_t destroyed;
} NevaWaitSet;

NevaEvent* event_create(uint64_t initial_count, uint64_t maximum_count);
NevaStatus event_signal(NevaEvent* event, uint64_t count);
NevaStatus event_complete(NevaEvent* event, NevaStatus status);
NevaStatus event_wait(NevaEvent* event, NevaThread* thread,
                      uint64_t deadline_ns, uint32_t flags,
                      TrapFrame* frame, int* blocked_out);
NevaStatus event_wait_epoch(NevaEvent* event, NevaThread* thread,
                            uint64_t deadline_ns, uint32_t flags,
                            uint64_t signal_epoch, TrapFrame* frame,
                            int* blocked_out);
NevaStatus event_wait_any(NevaEvent* const* events, uint32_t count,
                          NevaThread* thread, uint64_t deadline_ns,
                          uint32_t flags, TrapFrame* frame, int* blocked_out);
NevaStatus event_wait_any_ex(NevaEvent* const* events, uint32_t count,
                             NevaThread* thread, uint64_t deadline_ns,
                             uint32_t flags, TrapFrame* frame,
                             int* blocked_out, uint32_t* ready_index_out,
                             uint64_t* ready_mask_out);

// WaitSet management API (NV-H17).
NevaWaitSet* waitset_create(uint32_t capacity);
NevaStatus waitset_add(NevaWaitSet* set, NevaEvent* event, uint64_t key,
                       uint32_t flags);
NevaStatus waitset_mod(NevaWaitSet* set, NevaEvent* event, uint64_t key,
                       uint32_t flags);
NevaStatus waitset_del(NevaWaitSet* set, NevaEvent* event);
uint32_t waitset_drain_ready(NevaWaitSet* set, NevaWaitSetReadyItem* out_items,
                             uint32_t max_items);
NevaStatus waitset_wait_wakeup_epoch(NevaWaitSet* set, NevaThread* thread,
                                     uint64_t deadline_ns, uint32_t flags,
                                     uint64_t signal_epoch, TrapFrame* frame,
                                     int* blocked_out);
NevaStatus waitset_wait(NevaWaitSet* set, NevaThread* thread,
                        uint64_t deadline_ns, uint32_t flags, TrapFrame* frame,
                        NevaWaitSetReadyItem* out_items, uint32_t max_items,
                        uint32_t* out_count, int* blocked_out);
NevaStatus waitset_wait_epoch(NevaWaitSet* set, NevaThread* thread,
                              uint64_t deadline_ns, uint32_t flags,
                              uint64_t signal_epoch, TrapFrame* frame,
                              NevaWaitSetReadyItem* out_items,
                              uint32_t max_items, uint32_t* out_count,
                              int* blocked_out);
[[gnu::noinline]] void waitset_syscall_wait_resume(TrapFrame* frame, NevaThread* thread);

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
NevaStatus scheduler_event_wait_epoch(NevaEvent* event, NevaThread* thread,
                                      uint64_t deadline_ns, uint32_t flags,
                                      uint64_t signal_epoch, TrapFrame* frame,
                                      int* blocked_out);
NevaStatus scheduler_event_wait_any(NevaEvent* const* events, uint32_t count,
                                    NevaThread* thread, uint64_t deadline_ns,
                                    uint32_t flags, TrapFrame* frame,
                                    int* blocked_out);
NevaStatus scheduler_event_wait_any_ex(NevaEvent* const* events, uint32_t count,
                                       NevaThread* thread, uint64_t deadline_ns,
                                       uint32_t flags, TrapFrame* frame,
                                       int* blocked_out,
                                       uint32_t* ready_index_out,
                                       uint64_t* ready_mask_out);
void sched_event_any_unlink_locked(NevaThread* thread);
void scheduler_event_destroy(NevaEvent* event);
void scheduler_event_capability_removed(NevaEvent* event,
                                        uint32_t holder_pid);
