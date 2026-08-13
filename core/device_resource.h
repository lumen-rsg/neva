#pragma once

#include "dtb.h"
#include "object.h"
#include "thread.h"

// Initialize the bounded typed-resource catalog from validated DTB data.
void device_resource_init(const DtbInfo* hardware);
NevaObject* device_resource_catalog(void);

// Device mappings are DONTFORK and carry their own object references. They
// must be removed before an address space is destroyed or replaced.
void device_resource_unmap_all(NevaThread* thread);

// Emulate an access to a sub-page MMIO capability. Returns 1 only when the
// fault belonged to a valid mapped resource and was completed.
int device_resource_handle_mmio_fault(NevaThread* thread, TrapFrame* frame,
                                      uintptr_t fault_address, uint64_t esr);
