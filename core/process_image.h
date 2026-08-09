#pragma once

#include "mmu.h"

#include <stddef.h>
#include <stdint.h>

// Populate stack, trampolines, and argv in a fresh address space. The caller
// owns the address space and tears it down if construction fails.
int process_setup_user_address_space(AddressSpace* as, const char* argv_buf,
                                     size_t argv_len, int* out_argc);

// Read a complete executable image from the registered kernel VFS objects.
uint64_t vfs_open_executable(const char* name, void** out_buf, uint32_t* out_size);
