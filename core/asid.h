#pragma once

#include "mmu.h"
#include "cpulocal.h"

#define ASID_USER_LIMIT UINT8_MAX

// Internal lifetime protocol. Initialize once before secondary CPUs start.
// Each live user address space owns a unique tag, including unpublished spaces.
void asid_pool_init(AddressSpace* kernel);
NevaStatus asid_allocate(AddressSpace* as);
NevaStatus asid_activate(AddressSpace* as, uint32_t cpu);
// Caller must close/drain VM pins and exclude future scheduler/exec activation.
// BUSY preserves ownership while any CPU still has this space installed.
NevaStatus asid_retire(AddressSpace* as);
NevaStatus asid_invalidate_page(AddressSpace* as, uintptr_t address);
NevaStatus asid_invalidate_space(AddressSpace* as);

// Architecture boundary, called with the ASID lock and local IRQs masked.
// Both operations must complete their barriers before returning. No callbacks
// into the VM, scheduler, or allocator are permitted while this lock is held.
void asid_arch_activate(uint32_t cpu, uint16_t tag, uint64_t* pgd);
void asid_arch_invalidate(uint16_t tag, uintptr_t address, int whole_space);
