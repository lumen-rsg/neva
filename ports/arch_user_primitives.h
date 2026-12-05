#pragma once

#include <stdint.h>

// Pure architecture-neutral contract for userspace memory barriers,
// CPU relax hints, and confined 32-bit MMIO accessors.

void neva_memory_barrier(void);
void neva_cpu_relax(void);
uint32_t neva_mmio_read32(uintptr_t address);
void neva_mmio_write32(uintptr_t address, uint32_t value);
