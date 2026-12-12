#pragma once

#include "arch_user_syscall.h"
#include "neva_abi.h"

#include <stdint.h>

static inline NevaStatus sys_byte_stream_create(uint32_t* reader,
                                                uint32_t* writer) {
    NevaArchSyscallRet3 ret;
    neva_arch_syscall_ret3(SYS_BYTE_STREAM_CREATE, 0, 0, 0, &ret);
    if (reader) *reader = (uint32_t)ret.r1;
    if (writer) *writer = (uint32_t)ret.r2;
    return (NevaStatus)(int64_t)ret.r0;
}

static inline int64_t sys_event_create(uint64_t initial_count,
                                       uint64_t maximum_count) {
    return (int64_t)neva_arch_syscall3(
        SYS_EVENT_CREATE, initial_count, maximum_count, 0);
}

static inline NevaStatus sys_event_signal(uint32_t handle, uint64_t count) {
    return (NevaStatus)(int64_t)neva_arch_syscall2(
        SYS_EVENT_SIGNAL, handle, count);
}

static inline NevaStatus sys_event_wait(uint32_t handle, uint64_t deadline_ns,
                                        uint32_t flags) {
    return (NevaStatus)(int64_t)neva_arch_syscall3(
        SYS_EVENT_WAIT, handle, deadline_ns, flags);
}

static inline NevaStatus sys_event_wait_epoch(uint32_t handle,
                                              uint64_t deadline_ns,
                                              uint64_t epoch) {
    return (NevaStatus)(int64_t)neva_arch_syscall4(
        SYS_EVENT_WAIT, handle, deadline_ns, EVENT_WAIT_SIGNAL_EPOCH, epoch);
}

static inline NevaStatus sys_event_wait_any(const uint32_t* handles,
                                            uint32_t count,
                                            uint64_t deadline_ns,
                                            uint32_t flags) {
    return (NevaStatus)(int64_t)neva_arch_syscall4(
        SYS_EVENT_WAIT_ANY, (uint64_t)(uintptr_t)handles,
        (uint64_t)count, deadline_ns, (uint64_t)flags);
}

static inline NevaStatus sys_event_wait_any_epoch(const uint32_t* handles,
                                                  uint32_t count,
                                                  uint64_t deadline_ns,
                                                  uint64_t epoch) {
    return (NevaStatus)(int64_t)neva_arch_syscall5(
        SYS_EVENT_WAIT_ANY, (uint64_t)(uintptr_t)handles, (uint64_t)count,
        deadline_ns, EVENT_WAIT_SIGNAL_EPOCH, epoch);
}

static inline int64_t sys_futex(uintptr_t uaddr, uint32_t op, uint32_t val,
                                uint64_t arg3, uintptr_t uaddr2,
                                uint32_t val3) {
    return (int64_t)neva_arch_syscall6(
        SYS_FUTEX, (uint64_t)uaddr, (uint64_t)op, (uint64_t)val,
        arg3, (uint64_t)uaddr2, (uint64_t)val3);
}
