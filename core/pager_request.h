#pragma once

#include <stdint.h>

#include "pager.h"

struct FrameGrant;
struct NevaThread;
struct PagerObject;
struct VmObject;

#define PAGER_REQUEST_MAX_IN_FLIGHT 32U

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
    uint32_t snapshot_refs;
    struct PagerRequestRecord* next;
} PagerRequestRecord;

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
