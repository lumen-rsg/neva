#pragma once
#include "device_info.h"
#include "device_abi.h"
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uintptr_t physical_base;
    size_t byte_length;
    uint32_t flags;
} DeviceMmioRegion;

// Boot-owned hardware description. Callbacks fence a transport and mediate
// register access; protocol and filesystem policy belong to its EL0 driver.
typedef struct {
    const char* name;
    uintptr_t mmio_base;
    size_t mmio_bytes;
    uint64_t device_id;
    uint32_t vendor_id, hardware_id, device_class, intid;
    int level_irq;
    int (*quiesce)(void);
    int (*access)(uint32_t offset, int write, uint32_t* value);
} PlatformDevice;

const PlatformDevice* kernel_platform_device(void);

// Platform-neutral device descriptor published by platform adapters to core/.
typedef struct DeviceDescriptor {
    const char* name;
    uint32_t instance_index;
    uintptr_t mmio_base;
    size_t mmio_bytes;
    uint32_t mmio_count;
    DeviceMmioRegion mmio_regions[NEVA_DEVICE_MMIO_MAX];
    uint64_t device_id;
    uint32_t vendor_id;
    uint32_t hardware_id;
    uint32_t device_class;
    uint32_t intid;
    uint32_t dma_mode;
    uint32_t flags;
    uint8_t has_irq;
    uint8_t has_mmio;
    uint8_t level_irq;
    uint8_t is_usb;
    void* transport_context;
    int (*quiesce)(void* context);
    int (*access)(void* context, uint32_t offset, int write, uint32_t* value);
} DeviceDescriptor;

int platform_devices_discover(const DeviceInfo* info);
int platform_devices_register_usb(void);
