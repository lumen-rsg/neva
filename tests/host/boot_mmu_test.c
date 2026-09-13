#include "boot_mmu.h"
#include <assert.h>
#include <stdio.h>

int main(void) {
    boot_mmu_reset();
    assert(boot_mmu_map(0x1FF000, 0x2000, BOOT_MAP_RX) == 0);
    uint64_t rx = boot_mmu_descriptor(0x200000);
    assert((rx & (1ULL << 7)) && !(rx & (1ULL << 53)) && (rx & (1ULL << 54)));
    assert(!(rx & (1ULL << 6))); // Never EL0 accessible.
    assert(boot_mmu_map(0x201000, 0x1000, BOOT_MAP_RW) == 0);
    uint64_t rw = boot_mmu_descriptor(0x201000);
    assert(!(rw & (1ULL << 7)) && (rw & (1ULL << 53)) && (rw & (1ULL << 54)));
    assert(boot_mmu_map(0xFEB50000, 0x1000, BOOT_MAP_DEVICE) == 0);
    uint64_t device = boot_mmu_descriptor(0xFEB50000);
    assert(((device >> 2) & 7U) == 1 && (device & (1ULL << 53)));
    assert(boot_mmu_descriptor(0) == 0);
    assert(boot_mmu_descriptor(0x202000) == 0); // Guard remains absent.
    assert(boot_mmu_map(0x200000, 0x1000, BOOT_MAP_RW) < 0); // No permission widening.
    assert(boot_mmu_map(0x200001, 0x1000, BOOT_MAP_RO) < 0);
    assert(boot_mmu_map(0x200000, 0x1001, BOOT_MAP_RO) < 0);
    assert(boot_mmu_map(0x200000, 0, BOOT_MAP_RO) < 0);
    assert(boot_mmu_map((1ULL << 48) - 4096, 8192, BOOT_MAP_RW) < 0);
    assert(boot_mmu_map(UINTPTR_MAX - 4095, 8192, BOOT_MAP_RW) < 0);
    assert(boot_mmu_descriptor(1ULL << 48) == 0);
    boot_mmu_reset();
    assert(!boot_mmu_map(0x400000000, 0x200000000, BOOT_MAP_RW));
    uint64_t high = boot_mmu_descriptor(0x5FFFFF000);
    assert((high & 3U) == 1 && (high & (1ULL << 53)));
    assert((high & 0x0000FFFFFFFFF000ULL) == 0x5FFE00000);
    assert(boot_mmu_table_count() == 10);
    assert(boot_mmu_map(0x400001000, 4096, BOOT_MAP_RX) < 0);
    assert(!boot_mmu_descriptor(0x3FFFFF000) && !boot_mmu_descriptor(0x600000000));
    boot_mmu_reset();
    int exhausted = 0;
    for (size_t i = 0; i < 40; i++) {
        if (boot_mmu_map((i + 1) << 39, 4096, BOOT_MAP_RW) < 0) {
            exhausted = 1;
            break;
        }
    }
    assert(exhausted && boot_mmu_table_count() == 32);
    boot_mmu_reset();
    assert(boot_mmu_table_count() == 1 && !boot_mmu_descriptor(1ULL << 39));
    puts("boot_mmu_test: PASS (permissions, overlap, guards, bounds, exhaustion)");
    return 0;
}
