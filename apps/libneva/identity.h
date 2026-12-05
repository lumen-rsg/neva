#pragma once

#include "arch_user_syscall.h"
#include "libneva/rpc_methods.h"
#include "neva_abi.h"
#include "system.h"

#include <stdint.h>

// ============================================================================
// User Identity Wrappers
// ============================================================================

static inline uint16_t neva_getuid(void) {
    return (uint16_t)neva_arch_syscall0(SYS_GETUID);
}

static inline uint16_t neva_getgid(void) {
    return (uint16_t)neva_arch_syscall0(SYS_GETGID);
}

static inline int neva_setuid(uint16_t uid) {
    return (int)neva_arch_syscall1(SYS_SETUID, (uint64_t)uid);
}

static inline int neva_setgid(uint16_t gid) {
    return (int)neva_arch_syscall1(SYS_SETGID, (uint64_t)gid);
}

static inline uint16_t neva_geteuid(void) {
    return (uint16_t)neva_arch_syscall0(SYS_GETEUID);
}

static inline uint16_t neva_getegid(void) {
    return (uint16_t)neva_arch_syscall0(SYS_GETEGID);
}

static inline int neva_seteuid(uint16_t euid) {
    return (int)neva_arch_syscall1(SYS_SETEUID, (uint64_t)euid);
}

static inline int neva_setegid(uint16_t egid) {
    return (int)neva_arch_syscall1(SYS_SETEGID, (uint64_t)egid);
}

static inline int neva_getgroups(uint16_t* buf, int max) {
    return (int)neva_arch_syscall2(
        SYS_GETGROUPS, (uint64_t)(uintptr_t)buf, (uint64_t)(int64_t)max);
}

static inline int neva_setgroups(const uint16_t* buf, int count) {
    return (int)neva_arch_syscall2(
        SYS_SETGROUPS, (uint64_t)(uintptr_t)buf, (uint64_t)(int64_t)count);
}

// Get random bytes from kernel PRNG
static inline uint64_t neva_random(void) {
    return sys_rpc(3, SYSTEM_RPC_RANDOM, 0, 0);
}
