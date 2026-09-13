#pragma once
#include <stddef.h>
#include <stdint.h>

// Bounded, boot-image-owned page tables; this is not a general RAM allocator.
typedef enum {
    BOOT_MAP_RX,
    BOOT_MAP_RO,
    BOOT_MAP_RW,
    BOOT_MAP_DEVICE,
} BootMapKind;

void boot_mmu_reset(void);
// Page-aligned identity ranges only. A failed build is discarded/reset before
// enable; mapping failure may have consumed part of the bounded table arena.
int boot_mmu_map(uintptr_t start, size_t length, BootMapKind kind);
uint64_t boot_mmu_descriptor(uintptr_t address);
size_t boot_mmu_table_count(void);
int boot_mmu_enable(void);

// Secondary CPU joins immutable, PoC-published tables; it never rebuilds them.
int boot_mmu_join(void);

// Read-only root view for diagnostic address spaces that share the immutable
// bootstrap mappings. Borrowed tables must never be modified or freed.
const uint64_t* boot_mmu_root(void);
