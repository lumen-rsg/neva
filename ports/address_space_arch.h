#pragma once
#include <stdint.h>

// ASID lifetime operations run with the owner lock and local IRQs masked.
// Complete publication/invalidation barriers before returning; never call back
// into the VM, scheduler or allocator while the owner lock is held.
void asid_arch_activate(uint32_t cpu, uint16_t tag, uintptr_t pgd_physical);
void asid_arch_invalidate(uint16_t tag, uintptr_t address, int whole_space);

// Synchronous broadcast in the inner-shareable domain, including global leaves.
void address_space_arch_invalidate_all(void);
void address_space_arch_invalidate_global_page(uintptr_t address);
