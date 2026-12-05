#pragma once

#include <stdint.h>

#if defined(__aarch64__)
#include "arm64/primitives.h"
#else
static inline void neva_memory_barrier(void) {
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

static inline void neva_cpu_relax(void) {
}

static inline uint32_t neva_mmio_read32(uintptr_t address) {
    return *(const volatile uint32_t*)address;
}

static inline void neva_mmio_write32(uintptr_t address, uint32_t value) {
    *(volatile uint32_t*)address = value;
}
#endif
