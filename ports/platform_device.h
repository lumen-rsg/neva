#pragma once
#include <stddef.h>
#include <stdint.h>

// Boot-owned hardware description. Callbacks fence a transport and mediate
// register access; protocol and filesystem policy belong to its EL0 driver.
typedef struct {
    const char* name;
    uintptr_t mmio_base;
    size_t mmio_bytes;
    uint64_t device_id;
    uint32_t vendor_id, device_class, intid;
    int level_irq;
    int (*quiesce)(void);
    int (*access)(uint32_t offset, int write, uint32_t* value);
} PlatformDevice;

const PlatformDevice* kernel_platform_device(void);
