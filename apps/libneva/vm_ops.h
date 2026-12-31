#pragma once

#include "arch_user_syscall.h"
#include "neva_abi.h"
#include "pager.h"

#include <stddef.h>
#include <stdint.h>

static inline void* sys_sbrk(intptr_t increment) {
    return (void*)(uintptr_t)neva_arch_syscall1(
        SYS_SBRK, (uint64_t)increment);
}

#define NEVA_MAP_FAILED ((void*)(uintptr_t)-1)

static inline int64_t sys_mmap_raw(void* hint, size_t length, VmProt prot,
                                   uint32_t map_flags, uint32_t object_handle,
                                   uint64_t offset) {
    return (int64_t)neva_arch_syscall6(
        SYS_MMAP, (uint64_t)(uintptr_t)hint, length, (uint32_t)prot,
        map_flags, object_handle, offset);
}

static inline void* sys_mmap(void* hint, size_t length, VmProt prot,
                             uint32_t map_flags, uint32_t object_handle,
                             uint64_t offset) {
    int64_t result = sys_mmap_raw(hint, length, prot, map_flags,
                                  object_handle, offset);
    return result < 0 ? NEVA_MAP_FAILED : (void*)(uintptr_t)result;
}

static inline NevaStatus sys_munmap(void* address, size_t length) {
    return (NevaStatus)(int64_t)neva_arch_syscall2(
        SYS_MUNMAP, (uint64_t)(uintptr_t)address, length);
}

static inline NevaStatus sys_mprotect(void* address, size_t length,
                                      VmProt prot) {
    return (NevaStatus)(int64_t)neva_arch_syscall3(
        SYS_MPROTECT, (uint64_t)(uintptr_t)address, length, (uint32_t)prot);
}

static inline NevaStatus sys_madvise(void* address, size_t length,
                                     uint32_t advice) {
    return (NevaStatus)(int64_t)neva_arch_syscall3(
        SYS_MADVISE, (uint64_t)(uintptr_t)address, length, advice);
}

static inline int64_t sys_mremap_raw(void* old_address, size_t old_length,
                                     size_t new_length, uint32_t flags,
                                     void* new_address) {
    return (int64_t)neva_arch_syscall5(
        SYS_MREMAP, (uint64_t)(uintptr_t)old_address, old_length,
        new_length, flags, (uint64_t)(uintptr_t)new_address);
}

static inline int64_t sys_vmo_create_anonymous(uint64_t size_bytes,
                                               VmProt max_prot,
                                               uint32_t flags) {
    return (int64_t)neva_arch_syscall4(
        SYS_VMO_CREATE_ANONYMOUS, size_bytes, (uint32_t)max_prot, flags, 0);
}

static inline int64_t sys_pager_create(uint32_t service_port,
                                       uint64_t cache_limit_pages,
                                       uint32_t flags) {
    return (int64_t)neva_arch_syscall4(
        SYS_PAGER_CREATE, service_port, cache_limit_pages, flags, 0);
}

static inline int64_t sys_vmo_create_pager(
    uint32_t pager, const NevaPagerVmObjectCreateV1* request,
    size_t request_size) {
    return (int64_t)neva_arch_syscall4(
        SYS_VMO_CREATE_PAGER, pager, (uint64_t)(uintptr_t)request,
        request_size, 0);
}

static inline NevaStatus sys_pager_fail(uint32_t pager, uint64_t fault_cookie,
                                        NevaStatus terminal_status) {
    return (NevaStatus)(int64_t)neva_arch_syscall4(
        SYS_PAGER_FAIL, pager, fault_cookie,
        (uint64_t)(int64_t)terminal_status, 0);
}

static inline NevaStatus sys_pager_supply(uint32_t pager,
                                          uint64_t fault_cookie,
                                          uint32_t frame_grant,
                                          uint64_t valid_bytes) {
    return (NevaStatus)(int64_t)neva_arch_syscall4(
        SYS_PAGER_SUPPLY, pager, fault_cookie, frame_grant, valid_bytes);
}

static inline NevaStatus sys_vmo_invalidate(
    uint32_t vmo, uint64_t offset, uint64_t length,
    uint64_t new_size, uint64_t expected_generation, uint32_t flags) {
    return (NevaStatus)(int64_t)neva_arch_syscall6(
        SYS_VMO_INVALIDATE, vmo, offset, length, new_size,
        expected_generation, flags);
}

static inline NevaStatus sys_msync(void* address, uint64_t length,
                                   uint32_t flags, uint64_t deadline_ns) {
    return (NevaStatus)(int64_t)neva_arch_syscall4(
        SYS_MSYNC, (uint64_t)(uintptr_t)address, length, flags, deadline_ns);
}

static inline NevaStatus sys_pager_mark_clean(
    uint32_t pager, uint64_t object_id, uint64_t page_index,
    uint64_t dirty_generation, uint64_t frame_id, NevaStatus status) {
    return (NevaStatus)(int64_t)neva_arch_syscall6(
        SYS_PAGER_MARK_CLEAN, pager, object_id, page_index,
        dirty_generation, (uint64_t)(int64_t)status, frame_id);
}

// Shared Memory: Create a shared memory region of the given size.
// Returns a handle (or 0 on failure) that can be transferred via IPC.
static inline uint32_t sys_shm_create(size_t size) {
    return (uint32_t)neva_arch_syscall1(SYS_SHM_CREATE, (uint64_t)size);
}

// Shared Memory: Map a shared memory handle into the caller's address space.
// Returns the virtual address where the region was mapped (or -1 on failure).
static inline void* sys_shm_map(uint32_t handle) {
    return (void*)(uintptr_t)neva_arch_syscall1(
        SYS_SHM_MAP, (uint64_t)handle);
}

// Shared Memory: Unmap and release a shared memory mapping.
// Returns 0 on success, -1 on failure.
static inline int sys_shm_unmap(uint32_t handle) {
    return (int)neva_arch_syscall1(SYS_SHM_UNMAP, (uint64_t)handle);
}
