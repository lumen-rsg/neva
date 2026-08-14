#pragma once

#include <stdint.h>

#include "pager.h"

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

typedef struct PagerRequestRecord {
    struct VmObject* object;
    struct FrameGrant* grant;
    uint64_t cookie;
    uint64_t object_id;
    uint64_t object_generation;
    uint64_t page_index;
    PagerAccess access;
    PagerRequestState state;
    NevaStatus terminal_status;
    uint32_t snapshot_refs;
    uint32_t waiter_count;
    struct PagerRequestWaiter* wait_head;
    struct PagerRequestWaiter* wait_tail;
    struct PagerRequestRecord* next;
} PagerRequestRecord;

typedef struct PagerRequestWaiter {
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
NevaStatus pager_request_fail(struct PagerObject* pager,
                              uint64_t cookie,
                              NevaStatus terminal_status,
                              struct NevaThread* mapped_thread);
NevaStatus pager_request_waiter_enqueue(
    const PagerRequestSnapshot* snapshot,
    struct NevaThread* thread,
    struct AddressSpace* address_space,
    uintptr_t virtual_page,
    PagerAccess access,
    PagerRequestWaiter** waiter_out);
NevaStatus pager_request_waiter_cancel(
    PagerRequestWaiter* waiter,
    struct NevaThread* mapped_thread);
NevaStatus pager_request_waiter_take(struct PagerObject* pager,
                                     uint64_t cookie,
                                     PagerRequestWaiter** waiter_out);
NevaStatus pager_request_waiter_complete(PagerRequestWaiter* waiter);
