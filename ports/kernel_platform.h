#pragma once
#include "boot_memory.h"
#include "console.h"
#include "device_info.h"

typedef struct {
    uintptr_t uart, rtc, gicd, gicr;
    size_t gicd_size, gicr_size;
    uintptr_t fallback_ram_base;
    size_t fallback_ram_size;
    uintptr_t extra_mmio_base;
    size_t extra_mmio_size;
    int require_boot_memory_map;
    int rk3588;
    int dma_noncoherent;
} KernelPlatform;

const KernelPlatform* kernel_platform(void);
IConsole* kernel_console_init(void);
int kernel_console_enable_rx_irq(void);
void kernel_console_emergency_putc(char value);
// Build an owned RAM map, excluding firmware, image, and boot table storage.
int kernel_boot_memory(const DeviceInfo* info, BootMemoryMap* map);
void kernel_boot_publish(void);
void kernel_probe_prepare(IConsole* console, uint32_t reset_method);
