#pragma once

#include "dtb.h"
#include "platform_device.h"
#include "object.h"
#include "thread.h"

// Initialize the bounded typed-resource catalog from validated DTB data.
void device_resource_init_empty(void);
int device_resource_init_platform(const PlatformDevice* description);
void device_resource_init(const DtbInfo* hardware);
NevaObject* device_resource_catalog(void);
int device_resource_add_usb(void);

// Device mappings are DONTFORK and carry their own object references. They
// must be removed before an address space is destroyed or replaced.
void device_resource_unmap_all(NevaThread* thread);

// Service-domain retirement is split because scheduler stop runs under the
// scheduler lock. The stop half masks resources and detaches authority without
// destroying objects; the released half drops the deferred references later.
void device_resource_domain_stopped(NevaObject* domain);
void device_resource_domain_released(NevaObject* domain);

// Emulate an access to a sub-page MMIO capability. Returns 1 only when the
// fault belonged to a valid mapped resource and was completed.
int device_resource_handle_mmio_fault(NevaThread* thread, TrapFrame* frame,
                                      uintptr_t fault_address, uint64_t esr);
