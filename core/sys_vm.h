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
NevaStatus sys_vm_madvise(NevaThread* current, uintptr_t address,
                          size_t length, uint32_t advice);
int64_t sys_vm_mremap(NevaThread* current, uintptr_t old_address,
                      size_t old_length, size_t new_length, uint32_t flags,
                      uintptr_t new_address);
uint64_t sys_vm_sbrk(NevaThread* current, int64_t increment);
