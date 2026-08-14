#pragma once

#include <stdint.h>

#include "object.h"
#include "pager.h"
#include "spinlock.h"

typedef struct {
    NevaObject base;
    SpinLock lock;
    uint64_t object_id;
    uint64_t generation;
    uint64_t size_bytes;
    uint64_t resident_pages;
    uint64_t pager_id;
    VmProt max_prot;
    uint32_t flags;
} VmObject;

NevaStatus vm_object_validate_anonymous(uint64_t size_bytes,
                                        VmProt max_prot, uint32_t flags);
VmObject* vm_object_create_anonymous(uint64_t size_bytes,
                                     VmProt max_prot, uint32_t flags);
void vm_object_get_info(const VmObject* object, NevaVmObjectInfoV1* info);
