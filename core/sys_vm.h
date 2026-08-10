#pragma once

#include <stddef.h>
#include <stdint.h>

#include "thread.h"

int64_t sys_vm_mmap(NevaThread* current, uintptr_t hint, size_t length,
                    VmProt prot, uint32_t map_flags, uint32_t object_handle,
                    uint64_t offset);
NevaStatus sys_vm_munmap(NevaThread* current, uintptr_t address, size_t length);
NevaStatus sys_vm_mprotect(NevaThread* current, uintptr_t address,
                           size_t length, VmProt prot);
uint64_t sys_vm_sbrk(NevaThread* current, int64_t increment);
