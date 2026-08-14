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
    int32_t terminal_status;
    uint8_t terminal;
    uint8_t preserve_terminal_frame;
    uint8_t writable;
} FrameGrant;

FrameGrant* frame_grant_create(struct PagerObject* pager,
                               struct VmObject* object,
                               uint64_t fault_cookie,
                               uint64_t object_generation,
                               uint64_t page_index,
                               NevaStatus* status_out);
FrameGrant* frame_grant_create_resident(
    struct PagerObject* pager, struct VmObject* object,
    uint64_t dirty_generation, uint64_t object_generation,
    uint64_t page_index, uintptr_t physical_address,
    NevaStatus* status_out);
void frame_grant_get_info(FrameGrant* grant, NevaFrameGrantInfoV1* info);
int64_t frame_grant_map(FrameGrant* grant, struct NevaThread* thread);
NevaStatus frame_grant_unmap(FrameGrant* grant, struct NevaThread* thread);
NevaStatus frame_grant_revoke(FrameGrant* grant,
                              struct NevaThread* mapped_thread,
                              NevaStatus terminal_status);
// On success, transfers the grant's original frame owner to the caller.
NevaStatus frame_grant_take_frame(FrameGrant* grant,
                                  struct NevaThread* mapped_thread,
                                  uintptr_t* physical_address_out);
int frame_grant_is_terminal(FrameGrant* grant);
uint32_t frame_grant_mapped_process_id(FrameGrant* grant);
void frame_grant_unmap_all(struct NevaThread* thread);
