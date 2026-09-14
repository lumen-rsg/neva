#pragma once
#include "boot_mmu.h"
#include "kernel_address.h"

// Construction happens with translation disabled; tables belong to the Image.
void high_boot_reset(void);
int high_boot_map(uintptr_t virtual_address, uintptr_t physical, size_t length, BootMapKind kind);
int high_boot_identity(uintptr_t physical, size_t length, BootMapKind kind);
// Seal on the primary before enabling translation or publishing to CPUs.
int high_boot_seal(void);
int high_boot_enable(void);
uint64_t high_boot_descriptor(uintptr_t address);
uintptr_t high_boot_empty_root(void);
size_t high_boot_table_count(void);
// Called only from the physical trampoline. Never returns into a low C frame.
_Noreturn void high_boot_enter(uintptr_t image_physical, uintptr_t empty_root, uint64_t cpu);
