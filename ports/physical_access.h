#pragma once
#include <stdint.h>

// Access to already mapped, kernel-accessible RAM. These conversions do not
// allocate, map, or grant ownership. They must not be used for Image symbols,
// MMIO, DMA bus addresses or arbitrary virtual pointers.
void* physical_to_kernel(uintptr_t physical);
uintptr_t kernel_to_physical(const void* pointer);

// Select the linear RAM view before initializing any clients or starting CPUs.
// Zero retains the legacy identity view. Never change with live client pointers.
void physical_access_init(uintptr_t offset);
