#pragma once

#include <stdint.h>

#include "pager.h"
#include "spinlock.h"

struct FrameGrant;
struct NevaThread;
struct PagerObject;
struct VmObject;
struct AddressSpace;

#define PAGER_REQUEST_MAX_IN_FLIGHT 32U
#define PAGER_REQUEST_MAX_WAITERS   64U

typedef enum {
    PAGER_REQUEST_STATE_PREPARING = 1,
    PAGER_REQUEST_STATE_ACTIVE,
    PAGER_REQUEST_STATE_TERMINATING,
    PAGER_REQUEST_STATE_TERMINAL,
} PagerRequestState;

typedef enum {
    PAGER_DELIVERY_NONE = 0,
    PAGER_DELIVERY_QUEUED,
    PAGER_DELIVERY_ACKNOWLEDGED,
} PagerDeliveryState;

typedef struct PagerRequestRecord {
    struct VmObject* object;
    struct FrameGrant* grant;
    uint64_t cookie;
    uint64_t object_id;
    uint64_t object_generation;
    uint64_t page_index;
    PagerAccess access;
    PagerRequestState state;
    PagerDeliveryState delivery_state;
    NevaStatus terminal_status;
    uint32_t snapshot_refs;
    uint32_t waiter_count;
    struct PagerRequestWaiter* wait_head;
    struct PagerRequestWaiter* wait_tail;
    struct PagerRequestRecord* next;
} PagerRequestRecord;

typedef struct PagerRequestWaiter {
    SpinLock lifetime_lock;
    struct PagerObject* pager;
    PagerRequestRecord* request;
    struct NevaThread* thread;
    struct AddressSpace* address_space;
    uintptr_t virtual_page;
    uint64_t object_generation;
    uint64_t page_index;
    PagerAccess access;
    NevaStatus completion_status;
    struct PagerRequestWaiter* previous;
    struct PagerRequestWaiter* next;
    uint32_t references;
    uint8_t linked;
} PagerRequestWaiter;

typedef struct {
    struct PagerObject* pager;
    PagerRequestRecord* request;
    struct FrameGrant* grant;
    uint64_t cookie;
    uint8_t created;
} PagerRequestSnapshot;

NevaStatus pager_request_begin(struct PagerObject* pager,
                               struct VmObject* object,
                               uint64_t page_index,
                               PagerAccess access,
                               PagerRequestSnapshot* snapshot);
void pager_request_snapshot_release(PagerRequestSnapshot* snapshot);
NevaStatus pager_request_publish(const PagerRequestSnapshot* snapshot);
NevaStatus pager_request_fail(struct PagerObject* pager,
                              uint64_t cookie,
                              NevaStatus terminal_status,
                              struct NevaThread* mapped_thread);
NevaStatus pager_request_complete_failure(
    struct PagerObject* pager, uint64_t cookie,
    NevaStatus terminal_status, struct NevaThread* mapped_thread);
NevaStatus pager_request_complete_supply(
    struct PagerObject* pager, uint64_t cookie,
    struct FrameGrant* supplied_grant, uint64_t valid_bytes,
    struct NevaThread* mapped_thread);
// Completes a request already claimed as TERMINATING by VMO truncate.
NevaStatus pager_request_finish_truncate(
    struct PagerObject* pager, PagerRequestRecord* request);
NevaStatus pager_request_waiter_enqueue(
    const PagerRequestSnapshot* snapshot,
    struct NevaThread* thread,
    struct AddressSpace* address_space,
    uintptr_t virtual_page,
    PagerAccess access,
    PagerRequestWaiter** waiter_out);
NevaStatus pager_request_waiter_enqueue_blocked(
    const PagerRequestSnapshot* snapshot,
    struct NevaThread* thread,
    struct AddressSpace* address_space,
    uintptr_t virtual_page,
    PagerAccess access,
    PagerRequestWaiter** waiter_out);
// Consumes the snapshot. On success, blocked_out tells the trap boundary
// whether it must switch; a concurrent terminal wake instead returns ready
// with its synchronous signal pending.
NevaStatus pager_request_admit_blocked(
    PagerRequestSnapshot* snapshot,
    struct NevaThread* thread,
    struct AddressSpace* address_space,
    uintptr_t virtual_page,
    PagerAccess access,
    int* blocked_out);
NevaStatus pager_request_waiter_pin(PagerRequestWaiter* waiter);
void pager_request_waiter_unpin(PagerRequestWaiter* waiter);
NevaStatus pager_request_waiter_take(struct PagerObject* pager,
                                     uint64_t cookie,
                                     PagerRequestWaiter** waiter_out);
// Consumes the detached FIFO owner returned by waiter_take. A matching live
// scheduler record is completed and releases its independent owner.
NevaStatus pager_request_waiter_wake(PagerRequestWaiter* waiter);
// Consumes the SchedulerWaitRecord owner transferred by pager_wait_state_cancel;
// the waiter must not be used afterward unless another owner still holds it.
NevaStatus pager_request_waiter_finish_scheduler_cancel(
    PagerRequestWaiter* waiter, struct NevaThread* mapped_thread);
