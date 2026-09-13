#pragma once
#include <stddef.h>
#include <stdint.h>

#define BOOT_RAM_BANKS 16U
#define BOOT_RAM_RESERVATIONS 64U
#define BOOT_RAM_EXTENTS 128U
#define BOOT_PAGE_SIZE 4096UL

typedef struct { uint64_t base, size; } BootRamRange;
typedef struct {
    BootRamRange banks[BOOT_RAM_BANKS];
    BootRamRange reserved[BOOT_RAM_RESERVATIONS];
    size_t bank_count, reserved_count;
} BootMemoryMap;
typedef struct {
    BootRamRange usable[BOOT_RAM_EXTENTS];
    size_t count, pages, free_pages, cursor;
    uint8_t* bitmap;
} BootPmm;

// Single boot CPU only. Caller owns metadata for the allocator's lifetime and
// must include its physical storage in reservations. No physical RAM is touched
// during initialization. Banks must be disjoint; reservations may overlap.
int boot_pmm_init(BootPmm* pmm, const BootMemoryMap* map, uint8_t* bitmap, size_t bytes);
uintptr_t boot_pmm_alloc(BootPmm* pmm); // Zero means exhausted/uninitialized.
int boot_pmm_free(BootPmm* pmm, uintptr_t address); // Rejects foreign/double frees.
uintptr_t boot_pmm_address(const BootPmm* pmm, size_t index);
int boot_memory_reserve(BootMemoryMap* map, uint64_t base, uint64_t size);
