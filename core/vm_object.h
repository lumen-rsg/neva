#pragma once

#include <stdint.h>

#include "object.h"
#include "pager.h"
#include "spinlock.h"

struct PagerObject;
struct VmAreaBacking;

typedef struct VmObjectResidentPage {
    uintptr_t physical_address;
    uint64_t object_generation;
    uint64_t page_index;
    uint64_t dirty_generation;
    uint64_t pending_dirty_generation;
    uint64_t writeback_generation;
    NevaStatus dirty_error;
    uint32_t eviction_mappings;
    struct VmObjectResidentPage* next;
} VmObjectResidentPage;

typedef struct VmObject {
    NevaObject base;
    SpinLock lock;
    uint64_t object_id;
    uint64_t generation;
    uint64_t size_bytes;
    uint64_t resident_pages;
    uint64_t dirty_pages;
    uint64_t next_dirty_generation;
    uint64_t pager_id;
    uint64_t pager_generation;
    uint64_t stable_filesystem_id;
    uint64_t stable_object_id;
    uint64_t backing_generation;
    uint64_t pager_offset;
    struct PagerObject* pager;
    VmProt max_prot;
    uint32_t flags;
    VmObjectResidentPage* resident;
} VmObject;

NevaStatus vm_object_validate_anonymous(uint64_t size_bytes,
                                        VmProt max_prot, uint32_t flags);
VmObject* vm_object_create_anonymous(uint64_t size_bytes,
                                     VmProt max_prot, uint32_t flags);
NevaStatus vm_object_validate_pager_create(
    const NevaPagerVmObjectCreateV1* request);
VmObject* vm_object_create_pager(
    struct PagerObject* pager,
    const NevaPagerVmObjectCreateV1* request,
    NevaStatus* status_out);
// On success, the returned mapping record owns the caller's VMO reference.
struct VmAreaBacking* vm_object_mapping_backing_create_owned(
    VmObject* object);
void vm_object_get_info(const VmObject* object, NevaVmObjectInfoV1* info);
NevaStatus vm_object_resident_acquire(VmObject* object, uint64_t page_index,
                                      uintptr_t* physical_address_out,
                                      uint64_t* generation_out);
NevaStatus vm_object_anonymous_resident_get_or_alloc(
    VmObject* object, uint64_t page_index,
    uintptr_t* physical_address_out, uint64_t* generation_out);
NevaStatus vm_object_resize_anonymous(VmObject* object, uint64_t new_size);
// On success, the VMO owns both page metadata and the caller's frame owner.
NevaStatus vm_object_resident_commit_owned(VmObject* object,
                                           VmObjectResidentPage* page);
NevaStatus vm_object_invalidate_clean(VmObject* object, uint64_t offset,
                                      uint64_t length,
                                      uint64_t expected_generation,
                                      uint64_t* evicted_pages_out);
NevaStatus vm_object_truncate(VmObject* object, uint64_t offset,
                              uint64_t length, uint64_t new_size,
                              uint64_t expected_generation,
                              uint64_t* evicted_pages_out);
