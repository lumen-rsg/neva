#pragma once

#include <stdint.h>

static inline void neva_memory_barrier(void) {
    __asm__ volatile("dmb ish" ::: "memory");
}

static inline void neva_cpu_relax(void) {
    __asm__ volatile("yield" ::: "memory");
}

// The confined MMIO fault ABI accepts this exact 32-bit instruction form.
static inline uint32_t neva_mmio_read32(uintptr_t address) {
    uint32_t value;
    __asm__ volatile("ldr %w0, [%1]" : "=r"(value) : "r"(address) : "memory");
    return value;
}

static inline void neva_mmio_write32(uintptr_t address, uint32_t value) {
    __asm__ volatile("str %w0, [%1]" : : "r"(value), "r"(address) : "memory");
}
