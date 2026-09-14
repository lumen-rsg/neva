#pragma once
#include <stdint.h>

#define KERNEL_DIRECT_BASE 0xffff000000000000UL
#define KERNEL_IMAGE_BASE 0xffff800000000000UL
#define KERNEL_MMIO_BASE 0xffff900000000000UL
#define KERNEL_DIRECT_LIMIT (1UL << 47)
#define CPU_BOOT_STACK_BYTES 0x10000UL
#define CPU_BOOT_STACK_STRIDE 0x11000UL

// Existing kernel-owned MMIO mappings only, never a DMA bus-address conversion.
void* mmio_to_kernel(uintptr_t physical);
void mmio_access_init(uintptr_t offset);

// Linked Image symbols use their load offset, not the RAM direct-map offset.
uintptr_t kernel_image_to_physical(const void* image_pointer);
