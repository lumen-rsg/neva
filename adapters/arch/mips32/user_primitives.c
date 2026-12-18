#include "arch_user_primitives.h"

void neva_memory_barrier(void) {
    __asm__ volatile("sync" ::: "memory");
}

void neva_cpu_relax(void) {
    __asm__ volatile("sll $zero, $zero, 1" ::: "memory");
}

uint32_t neva_mmio_read32(uintptr_t address) {
    uint32_t value;
    __asm__ volatile("lw %0, 0(%1)" : "=r"(value) : "r"(address) : "memory");
    return value;
}

void neva_mmio_write32(uintptr_t address, uint32_t value) {
    __asm__ volatile("sw %0, 0(%1)" : : "r"(value), "r"(address) : "memory");
}
