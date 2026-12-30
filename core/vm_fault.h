#pragma once

#include "mmu.h"

struct NevaThread;

typedef enum {
    VM_ACCESS_READ = 1,
    VM_ACCESS_WRITE,
    VM_ACCESS_EXECUTE,
} VmAccessType;

typedef enum {
    VM_FAULT_RESOLVED = 0,
    VM_FAULT_INVALID,
    VM_FAULT_NO_MEMORY,
    VM_FAULT_RETRY,
} VmFaultResult;

VmFaultResult vm_fault_resolve(AddressSpace* as, uintptr_t address,
                               VmAccessType access);
NevaStatus vm_fault_admit_pager(struct NevaThread* thread,
                                uintptr_t address,
                                VmAccessType access,
                                int* blocked_out);
void vm_fault_handle_user(struct NevaThread* thread, uintptr_t address,
                          uintptr_t user_sp, VmAccessType access,
                          int* blocked_out, NevaStatus* pager_status_out,
                          VmFaultResult* fault_result_out);

// Validates the complete range against authoritative VMAs before resolving
// any lazy page. This is the user-copy boundary's fail-before-side-effects
// primitive.
NevaStatus vm_user_range_prepare(AddressSpace* as, uintptr_t address,
                                 size_t size, int write_access);
size_t vm_user_accessible_prefix(AddressSpace* as, uintptr_t address,
                                 size_t maximum, int write_access);
