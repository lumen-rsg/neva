#pragma once

#include <stdint.h>

#include "neva_abi.h"

struct FrameGrant;
struct NevaThread;
struct PagerObject;
struct VmObject;

typedef enum {
    PAGER_WRITEBACK_ACTIVE = 1,
    PAGER_WRITEBACK_COMPLETING = 2,
} PagerWritebackState;

typedef struct PagerWritebackRecord {
    struct VmObject* object;
    struct FrameGrant* grant;
    uint64_t object_id;
    uint64_t object_generation;
    uint64_t page_index;
    uint64_t dirty_generation;
    PagerWritebackState state;
    struct PagerWritebackRecord* next;
} PagerWritebackRecord;

NevaStatus vm_writeback_async(struct NevaThread* caller,
                              uintptr_t address, uint64_t length,
                              uint32_t flags, uint64_t deadline_ns);
NevaStatus pager_writeback_complete(
    struct PagerObject* pager, uint64_t object_id, uint64_t page_index,
    uint64_t dirty_generation, NevaStatus status,
    struct NevaThread* mapped_thread);
