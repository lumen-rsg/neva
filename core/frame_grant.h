#pragma once

#include <stdint.h>

#include "object.h"
#include "pager.h"
#include "spinlock.h"

struct NevaThread;
struct PagerObject;
struct VmObject;

typedef struct FrameGrant {
    NevaObject base;
    SpinLock lock;
    struct PagerObject* pager;
    struct VmObject* vm_object;
    uintptr_t physical_address;
    uintptr_t mapped_address;
    uint64_t frame_id;
    uint64_t fault_cookie;
    uint64_t object_generation;
    uint64_t page_index;
    uint32_t mapped_process_id;
    uint8_t request_counted;
} FrameGrant;

FrameGrant* frame_grant_create(struct PagerObject* pager,
                               struct VmObject* object,
                               uint64_t fault_cookie,
                               uint64_t object_generation,
                               uint64_t page_index,
                               NevaStatus* status_out);
void frame_grant_get_info(FrameGrant* grant, NevaFrameGrantInfoV1* info);
int64_t frame_grant_map(FrameGrant* grant, struct NevaThread* thread);
NevaStatus frame_grant_unmap(FrameGrant* grant, struct NevaThread* thread);
void frame_grant_unmap_all(struct NevaThread* thread);
