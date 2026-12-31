#pragma once

#include <stdint.h>

#include "object.h"
#include "pager.h"
#include "spinlock.h"

struct AddressSpace;
struct PagerObject;
struct VmArea;
struct VmAreaBacking;
struct VmObject;

#define VM_OBJECT_INLINE_BUCKETS 8U
#define VM_OBJECT_DYNAMIC_BUCKETS (USER_PAGE_SIZE / sizeof(void*))

typedef struct VmObjectResidentPage {
    uintptr_t physical_address;
    uint64_t object_generation;
    uint64_t page_index;
    uint64_t dirty_generation;
    uint64_t pending_dirty_generation;
    uint64_t writeback_generation;
    NevaStatus dirty_error;
    uint32_t eviction_mappings;
    uint8_t icache_synced;
    struct VmObjectResidentPage* prev;
    struct VmObjectResidentPage* next;
    struct VmObjectResidentPage* hash_next;
    struct VmObject* owner_object;
    struct VmObjectResidentPage* lru_prev;
    struct VmObjectResidentPage* lru_next;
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
    uint32_t seals;
    uint8_t revoked;
    uint8_t sealing_write;
    uintptr_t device_physical_base;
    NevaObject* device_owner;
    uint32_t device_mmio_flags;
    VmObjectResidentPage* resident;
    VmObjectResidentPage* resident_inline_buckets[VM_OBJECT_INLINE_BUCKETS];
    VmObjectResidentPage** resident_buckets;
    uint32_t resident_bucket_mask;
    SpinLock rmap_lock;
    struct VmArea* rmap_head;
    uint64_t rmap_generation;
    uint32_t rmap_vma_count;
} VmObject;

#define VM_OBJECT_STACK_SPACES 16U

typedef struct {
    struct AddressSpace* inline_spaces[VM_OBJECT_STACK_SPACES];
    struct AddressSpace** spaces;
    uint32_t count;
    uint64_t rmap_generation;
} VmObjectSpaceSet;

void vm_object_rmap_link(void* object_ptr, struct VmArea* area,
                         void* owner_state);
void vm_object_rmap_unlink(void* object_ptr, struct VmArea* area,
                           void* owner_state);
NevaStatus vm_object_space_set_collect(VmObject* object,
                                       VmObjectSpaceSet* set);
void vm_object_space_set_release(VmObjectSpaceSet* set);

NevaStatus vm_object_validate_anonymous(uint64_t size_bytes,
                                        VmProt max_prot, uint32_t flags);
VmObject* vm_object_create_anonymous(uint64_t size_bytes,
                                     VmProt max_prot, uint32_t flags);
VmObject* vm_object_create_device_aperture(NevaObject* owner,
                                            uintptr_t physical_base,
                                            uint64_t size_bytes,
                                            VmProt max_prot,
                                            uint32_t mmio_flags);
NevaStatus vm_object_validate_pager_create(
    const NevaPagerVmObjectCreateV1* request);
NevaStatus vm_object_validate_prefill(
    const NevaVmObjectPrefillV1* request);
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
// Lookup, insertion, and unlinking helpers for callers holding object->lock.
// When generation is zero, find matches any object_generation on the VMO.
VmObjectResidentPage* vm_object_resident_find_locked(
    const VmObject* object, uint64_t generation, uint64_t page_index);
void vm_object_resident_insert_locked(VmObject* object,
                                      VmObjectResidentPage* page);
void vm_object_resident_unlink_locked(VmObject* object,
                                      VmObjectResidentPage* page);

NevaStatus vm_object_truncate(VmObject* object, uint64_t offset,
                              uint64_t length, uint64_t new_size,
                              uint64_t expected_generation,
                              uint64_t* evicted_pages_out);
NevaStatus vm_object_add_seals(VmObject* object, uint32_t seals,
                               uint32_t* current_seals_out);
NevaStatus vm_object_revoke(VmObject* object);
int pager_evict_one_clean_lru(struct PagerObject* pager);
