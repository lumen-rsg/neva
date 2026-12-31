//
// Safe userspace memory access interface for Neva Microkernel.
//

#pragma once

#include "mmu.h"
#include "object.h"
#include <stddef.h>
#include <stdint.h>

// Validate an entire EL0 range without accessing it. Writable validation also
// requires every leaf PTE to permit user writes.
// Returns 1 when accessible or 0 for an invalid, unmapped, or protected range.
int user_range_accessible(AddressSpace* as, uintptr_t address, size_t size,
                          int write_access);

// Copy bytes from an EL0-readable range into kernel memory.
// Returns 0 on success or -1 if any page is invalid or inaccessible.
int copy_from_user(AddressSpace* as, void* kernel_dst, uintptr_t user_src,
                   size_t size);

// Copy bytes from kernel memory into an EL0-writable range.
// Returns 0 on success or -1 if any page is invalid, inaccessible, or read-only.
int copy_to_user(AddressSpace* as, uintptr_t user_dst, const void* kernel_src,
                 size_t size);

// Copy a NUL-terminated userspace string into a kernel buffer.
// The destination is always NUL-terminated when dst_size is non-zero.
// Returns the string length on success or -1 for an invalid range or missing NUL.
int copy_string_from_user(AddressSpace* as, char* kernel_dst, size_t dst_size,
                          uintptr_t user_src);

// RPC-aware variants use the caller address space for EL0-originated messages
// and ordinary kernel pointers for trusted kernel-internal messages.
int copy_from_rpc(const NevaMessage* msg, void* kernel_dst, uintptr_t source,
                  size_t size);
int copy_to_rpc(const NevaMessage* msg, uintptr_t destination,
                const void* kernel_src, size_t size);
int copy_string_from_rpc(const NevaMessage* msg, char* kernel_dst,
                         size_t dst_size, uintptr_t source);
int rpc_range_accessible(const NevaMessage* msg, uintptr_t address,
                         size_t size, int write_access);

// Architecture-optional direct EL1 user-memory fast paths for the currently
// active address space. Implementations must strictly validate EL0 bounds,
// hardware EL0 permissions, and non-device RAM attributes, and toggle PAN
// cleanly around exception-fixup-protected accesses.
int arch_user_copy_from(void* kernel_dst, uintptr_t user_src, size_t size);
int arch_user_copy_to(uintptr_t user_dst, const void* kernel_src, size_t size);
int arch_user_copy_string(char* kernel_dst, size_t dst_size, uintptr_t user_src);
int arch_user_range_accessible(uintptr_t user_addr, size_t size, int write_access);
int arch_fault_copy_cstr(char* kernel_dst, const uint8_t* kernel_src,
                         size_t max_len, size_t* out_len);
