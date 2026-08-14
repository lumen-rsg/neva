#pragma once

#include <stdint.h>

#include "neva_abi.h"
#include "thread.h"

struct FrameGrant;
struct NevaEvent;
struct NevaThread;
struct PagerObject;
struct PagerWritebackBatchMember;
struct VmObject;

typedef enum {
    PAGER_WRITEBACK_ACTIVE = 1,
    PAGER_WRITEBACK_COMPLETING = 2,
} PagerWritebackState;

typedef struct PagerWritebackRecord {
    struct VmObject* object;
    struct FrameGrant* grant;
    struct NevaEvent* completion_event;
    uint64_t object_id;
    uint64_t object_generation;
    uint64_t page_index;
    uint64_t dirty_generation;
    uint64_t attempt_id;
    PagerWritebackState state;
    struct PagerWritebackBatchMember* batch_waiters;
    struct PagerWritebackRecord* next;
} PagerWritebackRecord;

NevaStatus vm_writeback_async(struct NevaThread* caller,
                              uintptr_t address, uint64_t length,
                              uint32_t flags, uint64_t deadline_ns);
NevaStatus vm_writeback_sync(
    struct NevaThread* caller, uintptr_t address, uint64_t length,
    uint32_t flags, uint64_t deadline_ns, TrapFrame* frame,
    int* blocked_out);
NevaStatus pager_writeback_complete(
    struct PagerObject* pager, uint64_t object_id, uint64_t page_index,
    uint64_t dirty_generation, uint64_t frame_id, NevaStatus status,
    struct NevaThread* mapped_thread);
