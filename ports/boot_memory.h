#pragma once
#include <stddef.h>
#include <stdint.h>

// Bounded physical memory ownership description supplied at boot.
#define BOOT_RAM_BANKS 16U
#define BOOT_RAM_RESERVATIONS 64U

typedef struct { uint64_t base, size; } BootRamRange;
typedef struct {
    BootRamRange banks[BOOT_RAM_BANKS];
    BootRamRange reserved[BOOT_RAM_RESERVATIONS];
    size_t bank_count, reserved_count;
} BootMemoryMap;
