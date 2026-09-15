#pragma once
#include "console.h"
#include "dtb.h"
#include "psci.h"

typedef struct {
    uintptr_t uart, gicd, gicr;
    size_t gicd_size, gicr_size;
    int rk3588;
} KernelPlatform;

const KernelPlatform* kernel_platform(void);
IConsole* kernel_console_init(void);
int kernel_console_enable_rx_irq(void);
void kernel_console_emergency_putc(char value);
// Build an owned RAM map, excluding firmware, Image and live DTB storage.
int kernel_boot_memory(uintptr_t dtb, DtbInfo* info, BootMemoryMap* map);
void kernel_boot_publish(void);
void kernel_probe_prepare(IConsole* console, PsciConduit reset_conduit);
