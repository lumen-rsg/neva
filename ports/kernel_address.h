#pragma once
#include <stdint.h>
#include "arch/kernel_address.h"

// Existing kernel-owned MMIO mappings only, never a DMA bus-address conversion.
void* mmio_to_kernel(uintptr_t physical);
void mmio_access_init(uintptr_t offset);

// Linked Image symbols use their load offset, not the RAM direct-map offset.
uintptr_t kernel_image_to_physical(const void* image_pointer);
