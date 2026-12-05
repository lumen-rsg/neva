#pragma once

#include "arch_user_syscall.h"
#include "neva_abi.h"

#include <stdint.h>

// ============================================================================
// Signal Definitions and Wrappers
// ============================================================================

#define SIGHUP  1
#define SIGINT  2
#define SIGILL  4
#define SIGBUS  7
#define SIGKILL 9
#define SIGSEGV 11
#define SIGTERM 15
#define SIGUSR1 16
#define SIGUSR2 17
#define SIGCHLD 18
#define SIGCONT 19
#define SIGSTOP 20
#define SIGTSTP 21
#define SIGTTIN 22
#define SIGTTOU 23

typedef void (*sighandler_t)(int sig);
#define SIG_DFL ((sighandler_t)0)
#define SIG_IGN ((sighandler_t)1)
#define SIG_ERR ((sighandler_t)-1)

static inline sighandler_t sys_sigaction(int sig, sighandler_t handler) {
    return (sighandler_t)(uintptr_t)neva_arch_syscall2(
        SYS_SIGACTION, (uint64_t)(int64_t)sig, (uint64_t)(uintptr_t)handler);
}

static inline int sys_kill(uint32_t pid, int sig) {
    return (int)neva_arch_syscall2(
        SYS_KILL, (uint64_t)pid, (uint64_t)(int64_t)sig);
}

static inline uint64_t sys_signal_mask(uint32_t operation, uint32_t mask) {
    return neva_arch_syscall2(SYS_SIGNAL_MASK, operation, mask);
}

static inline uint64_t sys_signal_epoch(void) {
    NevaArchSyscallRet2 ret = neva_arch_syscall_ret2_4(
        SYS_SIGNAL_MASK, 3, 0, 0, 0);
    return ret.r1;
}

static inline NevaStatus sys_signal_suspend(uint32_t mask) {
    return (NevaStatus)(int64_t)neva_arch_syscall1(SYS_SIGNAL_SUSPEND, mask);
}

static inline sighandler_t sys_signal_action(int sig, sighandler_t handler,
                                             uint32_t mask, int update,
                                             uint32_t* old_mask) {
    NevaArchSyscallRet2 ret = neva_arch_syscall_ret2_4(
        SYS_SIGNAL_ACTION, (uint64_t)(int64_t)sig,
        (uint64_t)(uintptr_t)handler, mask, (uint64_t)(int64_t)update);
    if (old_mask) *old_mask = (uint32_t)ret.r1;
    return (sighandler_t)(uintptr_t)ret.r0;
}
