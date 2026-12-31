#pragma once

#include "mmu.h"
#include "cpulocal.h"
#include "address_space_arch.h"

#define ASID_USER_LIMIT UINT8_MAX

// Internal lifetime protocol. Initialize once before any CPU uses this pool.
// Each live user address space owns a unique tag, including unpublished spaces.
void asid_pool_init(AddressSpace* kernel);
// Optional boot-time upgrade from 8-bit to 16-bit hardware ASIDs once TCR.AS=1.
NevaStatus asid_pool_set_hardware_limit(uint16_t max_asid);
NevaStatus asid_allocate(AddressSpace* as);
NevaStatus asid_activate(AddressSpace* as, uint32_t cpu);
// Caller must close/drain VM pins and exclude future scheduler/exec activation.
// BUSY preserves ownership while any CPU still has this space installed.
NevaStatus asid_retire(AddressSpace* as);
NevaStatus asid_invalidate_page(AddressSpace* as, uintptr_t address);
NevaStatus asid_invalidate_space(AddressSpace* as);
