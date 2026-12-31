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

static inline NevaStatus sys_event_wait_any_ex(
        const uint32_t* handles, uint32_t count,
        uint64_t deadline_ns, uint32_t flags, uint64_t signal_epoch,
        uint32_t* ready_index_out, uint64_t* ready_mask_out) {
    NevaArchSyscallRet5 ret;
    neva_arch_syscall_ret5(
        SYS_EVENT_WAIT_ANY_EX, (uint64_t)(uintptr_t)handles, (uint64_t)count,
        deadline_ns, (uint64_t)flags, signal_epoch, &ret);
    if (ready_index_out) *ready_index_out = (uint32_t)ret.r1;
    if (ready_mask_out) *ready_mask_out = ret.r2;
    return (NevaStatus)(int64_t)ret.r0;
}

static inline int64_t sys_waitset_create(uint32_t capacity, uint32_t flags) {
    return (int64_t)neva_arch_syscall2(
        SYS_WAITSET_CREATE, (uint64_t)capacity, (uint64_t)flags);
}

static inline NevaStatus sys_waitset_ctl(uint32_t waitset, uint32_t op,
                                         uint32_t event_handle, uint64_t key,
                                         uint32_t flags) {
    return (NevaStatus)(int64_t)neva_arch_syscall5(
        SYS_WAITSET_CTL, (uint64_t)waitset, (uint64_t)op,
        (uint64_t)event_handle, key, (uint64_t)flags);
}

static inline int64_t sys_waitset_wait(uint32_t waitset,
                                       NevaWaitSetReadyItem* out_items,
                                       uint32_t max_items,
                                       uint64_t deadline_ns,
                                       uint32_t flags,
                                       uint64_t signal_epoch) {
    return (int64_t)neva_arch_syscall6(
        SYS_WAITSET_WAIT, (uint64_t)waitset, (uint64_t)(uintptr_t)out_items,
        (uint64_t)max_items, deadline_ns, (uint64_t)flags, signal_epoch);
}

static inline int64_t sys_futex(uintptr_t uaddr, uint32_t op, uint32_t val,
                                uint64_t arg3, uintptr_t uaddr2,
                                uint32_t val3) {
    return (int64_t)neva_arch_syscall6(
        SYS_FUTEX, (uint64_t)uaddr, (uint64_t)op, (uint64_t)val,
        arg3, (uint64_t)uaddr2, (uint64_t)val3);
}
