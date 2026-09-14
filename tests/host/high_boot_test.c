#include "high_boot.h"
#include <assert.h>
#include <stdio.h>

#define PA_MASK 0x0000fffffffff000UL

int main(void) {
    high_boot_reset();
    assert(high_boot_table_count() == 3);
    assert(high_boot_map(0x2000000, 0x2000000, 4096, BOOT_MAP_RX) < 0);
    assert(high_boot_map(KERNEL_DIRECT_BASE, KERNEL_DIRECT_LIMIT, 4096, BOOT_MAP_RW) < 0);
    assert(high_boot_map(KERNEL_DIRECT_BASE, 0, 4096, (BootMapKind)-1) < 0);
    assert(high_boot_map(KERNEL_DIRECT_BASE + 1, 0, 4096, BOOT_MAP_RW) < 0);
    assert(high_boot_map(KERNEL_DIRECT_BASE, 1, 4096, BOOT_MAP_RW) < 0);
    assert(high_boot_identity(0x2000000, 4096, BOOT_MAP_RX) == 0);
    assert(high_boot_map(KERNEL_IMAGE_BASE, 0x2000000, 4096, BOOT_MAP_RX) == 0);
    assert(high_boot_map(KERNEL_DIRECT_BASE + 0x2000000, 0x2000000, 4096, BOOT_MAP_RO) == 0);
    assert(high_boot_map(KERNEL_IMAGE_BASE, 0x2100000, 4096, BOOT_MAP_RX) < 0);
    uint64_t image = high_boot_descriptor(KERNEL_IMAGE_BASE);
    uint64_t alias = high_boot_descriptor(KERNEL_DIRECT_BASE + 0x2000000);
    assert((image & PA_MASK) == 0x2000000 && (image & (1UL << 7)) && !(image & (1UL << 53)));
    assert((alias & PA_MASK) == 0x2000000 && (alias & (1UL << 7)) && (alias & (1UL << 53)));
    assert(!high_boot_descriptor(KERNEL_IMAGE_BASE + 4096));
    assert(!high_boot_descriptor(0x2100000));
    assert(high_boot_map(KERNEL_DIRECT_BASE + 0x400000000, 0x400000000, 1UL << 21, BOOT_MAP_RW) == 0);
    uint64_t block = high_boot_descriptor(KERNEL_DIRECT_BASE + 0x400001000);
    assert((block & 3) == 1 && (block & PA_MASK) == 0x400000000 && (block & (1UL << 53)));
    assert(!high_boot_descriptor(KERNEL_DIRECT_BASE + 0x300000000));
    assert(high_boot_map(KERNEL_MMIO_BASE, 0xfeb50000, 4096, BOOT_MAP_DEVICE) == 0);
    assert(high_boot_descriptor(KERNEL_MMIO_BASE) & (1UL << 2));
    assert(high_boot_seal() == 0);
    size_t tables = high_boot_table_count();
    high_boot_reset();
    assert(high_boot_table_count() == tables);
    assert(high_boot_map(KERNEL_IMAGE_BASE + 4096, 0x2001000, 4096, BOOT_MAP_RW) < 0);
    assert(high_boot_identity(0x2100000, 4096, BOOT_MAP_RW) < 0);
    assert(high_boot_descriptor(KERNEL_IMAGE_BASE) == image);
    assert(high_boot_seal() < 0);
    puts("high boot tables: PASS");
    return 0;
}
