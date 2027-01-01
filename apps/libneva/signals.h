#pragma once

#include "arch_user_syscall.h"
#include "neva_abi.h"

#include <stdint.h>

// ============================================================================
// Signal Definitions and Wrappers
// ============================================================================

#define SIGHUP    1
#define SIGINT    2
#define SIGQUIT   3
#define SIGILL    4
#define SIGBUS    7
#define SIGKILL   9
#define SIGSEGV   11
#define SIGTERM   15
#define SIGUSR1   16
#define SIGUSR2   17
#define SIGCHLD   18
#define SIGCONT   19
#define SIGSTOP   20
#define SIGTSTP   21
#define SIGTTIN   22
#define SIGTTOU   23
#define SIGXCPU   24
#define SIGXFSZ   25
#define SIGVTALRM 26
#define SIGPROF   27
#define SIGWINCH  28
#define SIGIO     29
#define SIGPWR    30
#define SIGSYS    31
#define SIGRTMIN  32
#define SIGRTMAX  63
#define NSIG      64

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

static inline NevaStatus neva_tgkill(uint32_t tgid, uint32_t tid, int sig) {
    return (NevaStatus)(int64_t)neva_arch_syscall3(
        SYS_TGKILL, (uint64_t)tgid, (uint64_t)tid, (uint64_t)(int64_t)sig);
}

static inline uint64_t sys_signal_mask(uint32_t operation, uint64_t mask) {
    return neva_arch_syscall2(SYS_SIGNAL_MASK, operation, mask);
}

static inline uint64_t sys_signal_epoch(void) {
    NevaArchSyscallRet2 ret = neva_arch_syscall_ret2_4(
        SYS_SIGNAL_MASK, 3, 0, 0, 0);
    return ret.r1;
}

static inline NevaStatus sys_signal_suspend(uint64_t mask) {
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

static inline uint64_t neva_signal_action(int sig, uint64_t handler,
                                          uint64_t mask, int update,
                                          uint64_t* old_mask) {
    NevaArchSyscallRet2 ret = neva_arch_syscall_ret2_4(
        SYS_SIGNAL_ACTION, (uint64_t)(int64_t)sig,
        handler, mask, (uint64_t)(int64_t)update);
    if (old_mask) *old_mask = ret.r1;
    return ret.r0;
}

static inline uint64_t neva_signal_pending(void) {
    return neva_arch_syscall1(SYS_SIGNAL_PENDING, 0ULL);
}

static inline NevaStatus neva_signal_altstack(
    const NevaSignalAltStackV1* next, NevaSignalAltStackV1* prev) {
    return (NevaStatus)(int64_t)neva_arch_syscall2(
        SYS_SIGNAL_ALTSTACK,
        (uint64_t)(uintptr_t)next, (uint64_t)(uintptr_t)prev);
}

static inline void neva_signal_unwind(uintptr_t target_sp) {
    (void)neva_arch_syscall1(SYS_SIGNAL_UNWIND, (uint64_t)target_sp);
}
