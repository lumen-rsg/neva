#pragma once

#include "arch_user_syscall.h"
#include "neva_abi.h"

#include <stdint.h>

static inline int sys_handle_close(uint32_t handle) {
    return (int)neva_arch_syscall1(SYS_HANDLE_CLOSE, handle);
}

static inline int64_t sys_handle_get_flags(uint32_t handle) {
    return (int64_t)neva_arch_syscall1(SYS_HANDLE_GET_FLAGS, handle);
}

static inline NevaStatus sys_handle_set_flags(uint32_t handle,
                                              uint32_t flags) {
    return (NevaStatus)(int64_t)neva_arch_syscall2(
        SYS_HANDLE_SET_FLAGS, handle, flags);
}

static inline uint32_t sys_handle_dup(uint32_t handle, uint32_t rights) {
    return (uint32_t)neva_arch_syscall2(SYS_HANDLE_DUP, handle, rights);
}

// Revoke a capability handle from another process (0 = all other processes)
static inline int sys_revoke(uint32_t handle, uint32_t target_pid) {
    return (int)neva_arch_syscall2(SYS_REVOKE, handle, target_pid);
}

static inline uint32_t sys_credential_mint(uint32_t authority,
                                           uint32_t target_pid,
                                           uint16_t uid, uint16_t gid) {
    return (uint32_t)neva_arch_syscall3(
        SYS_CREDENTIAL_MINT, authority, target_pid,
        ((uint64_t)uid << 16) | gid);
}

static inline int sys_credential_apply(uint32_t token) {
    return (int)neva_arch_syscall1(SYS_CREDENTIAL_APPLY, token);
}
