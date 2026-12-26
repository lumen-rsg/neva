#pragma once

#include "arch_user_syscall.h"
#include "job_control.h"
#include "libneva/capability.h"
#include "libneva/rpc_methods.h"
#include "libneva/services.h"
#include "neva_abi.h"

#include <stddef.h>
#include <stdint.h>

// Spawn delegates a send endpoint for the parent in this fixed bootstrap slot.
#define NEVA_PARENT_ENDPOINT 4U

static inline void sys_yield(void) {
    (void)neva_arch_syscall0(SYS_YIELD);
}

// Retired pathname ABI. Production kernels return NEVA_STATUS_NOT_SUPPORTED.
static inline uint64_t sys_spawn_argv(const char* name, const char* argv_buf,
                                      size_t argv_len) {
    return neva_arch_syscall3(
        SYS_SPAWN, (uint64_t)(uintptr_t)name,
        (uint64_t)(uintptr_t)argv_buf, (uint64_t)argv_len);
}

static inline uint64_t sys_spawn(const char* name) {
    return sys_spawn_argv(name, NULL, 0);
}

// Retired pathname/custom-console ABI; retained only for negative probes.
static inline uint64_t sys_spawn_with_console(const char* name,
                                              uint32_t console_handle,
                                              const char* argv_buf,
                                              size_t argv_len) {
    return neva_arch_syscall4(
        SYS_SPAWN_WITH_CONSOLE, (uint64_t)(uintptr_t)name,
        (uint64_t)console_handle, (uint64_t)(uintptr_t)argv_buf,
        (uint64_t)argv_len);
}

static inline void __attribute__((noreturn)) sys_exit(int code) {
    neva_arch_syscall1_noreturn(SYS_EXIT, (uint64_t)(int64_t)code);
}

static inline void __attribute__((noreturn)) sys_thread_exit(
    int code, uintptr_t unmap_base, size_t unmap_size) {
    neva_arch_syscall3(
        SYS_THREAD_EXIT, (uint64_t)(int64_t)code,
        (uint64_t)unmap_base, (uint64_t)unmap_size);
    for (;;) {}
}

static inline uint32_t sys_getpid(void) {
    return (uint32_t)neva_arch_syscall0(SYS_GETPID);
}

static inline uint32_t sys_gettid(void) {
    return (uint32_t)neva_arch_syscall0(SYS_GETTID);
}

static inline int64_t sys_thread_create(const NevaThreadCreateV1* req) {
    return (int64_t)neva_arch_syscall1(
        SYS_THREAD_CREATE, (uint64_t)(uintptr_t)req);
}

static inline uint32_t sys_set_tid_address(uintptr_t clear_tid_va) {
    return (uint32_t)neva_arch_syscall1(
        SYS_SET_TID_ADDRESS, (uint64_t)clear_tid_va);
}

static inline int64_t sys_set_tls_base(uintptr_t tls_base) {
    return (int64_t)neva_arch_syscall1(
        SYS_SET_TLS_BASE, (uint64_t)tls_base);
}

// Sleep for the specified duration in milliseconds.
static inline void sys_sleep(uint64_t ms) {
    (void)neva_arch_syscall1(SYS_SLEEP, ms);
}

typedef struct {
    NevaStatus status;
    uint32_t child_pid;
    int32_t exit_status;
    WaitKind kind;
    uint32_t termination_signal;
} NevaWaitResult;

static inline NevaWaitResult sys_wait_raw(uint32_t selector, uint32_t options,
                                          uint64_t deadline_ns) {
    NevaArchSyscallRet5 ret;
    neva_arch_syscall_ret5(SYS_WAIT, selector, options, deadline_ns, 0, 0, &ret);
    return (NevaWaitResult){
        .status = (NevaStatus)(int64_t)ret.r0,
        .child_pid = (uint32_t)ret.r1,
        .exit_status = (int32_t)ret.r2,
        .kind = (WaitKind)ret.r3,
        .termination_signal = (uint32_t)ret.r4,
    };
}

static inline NevaWaitResult sys_wait_capability(
    uint32_t selector, uint32_t options, uint64_t deadline_ns) {
    NevaArchSyscallRet5 ret;
    neva_arch_syscall_ret5(
        SYS_WAIT_CAPABILITY, selector, options, deadline_ns, 0, 0, &ret);
    return (NevaWaitResult){
        .status = (NevaStatus)(int64_t)ret.r0,
        .child_pid = (uint32_t)ret.r1,
        .exit_status = (int32_t)ret.r2,
        .kind = (WaitKind)ret.r3,
        .termination_signal = (uint32_t)ret.r4,
    };
}

static inline int sys_wait(uint32_t pid) {
    NevaWaitResult result = sys_wait_raw(
        pid, WAIT_REPORT_EXITED, NEVA_DEADLINE_INFINITE);
    return result.status == NEVA_STATUS_OK ? result.exit_status : result.status;
}

// ============================================================================
// fork() / exec() Wrappers
// ============================================================================

typedef struct {
    int64_t child_pid;
    uint32_t child_process_handle;
} NevaForkResult;

static inline NevaForkResult sys_fork_capability(void) {
    NevaArchSyscallRet2 ret = neva_arch_syscall_ret2_4(SYS_FORK, 0, 0, 0, 0);
    int64_t child_pid = (int64_t)ret.r0;
    return (NevaForkResult){
        .child_pid = child_pid,
        .child_process_handle = child_pid > 0 && ret.r1 <= UINT32_MAX
            ? (uint32_t)ret.r1 : 0,
    };
}

static inline NevaForkResult sys_fork_capability_flags(uint32_t flags) {
    NevaArchSyscallRet2 ret = neva_arch_syscall_ret2_4(
        SYS_FORK, flags, 0, 0, 0);
    int64_t child_pid = (int64_t)ret.r0;
    return (NevaForkResult){
        .child_pid = child_pid,
        .child_process_handle = child_pid > 0 && ret.r1 <= UINT32_MAX
            ? (uint32_t)ret.r1 : 0,
    };
}

// Compatibility fork returns only the display PID. Capability-aware callers
// use sys_fork_capability(); this wrapper closes the otherwise unobserved
// Process capability so repeated legacy forks do not leak authority.
static inline int64_t sys_fork(void) {
    NevaForkResult result = sys_fork_capability();
    if (result.child_pid > 0 && result.child_process_handle) {
        (void)sys_handle_close(result.child_process_handle);
    }
    return result.child_pid;
}

// Prefault the bounded metadata and writable initializer pages required by the
// kernel's executable-VMO commit transaction.
int neva_prepare_exec_vmo(uint32_t executable);
int neva_item_c_benchmark(uint32_t root);

// Replace the current image from an execute-authorized capability.
// Returns -1 on error and does not return on success. Path resolution, when
// needed by a compatibility caller, happens in EL0 before this syscall.
static inline int sys_exec_handle(uint32_t executable, const char* argv_buf,
                                  size_t argv_len) {
    return (int)neva_arch_syscall4(
        SYS_EXEC, executable, (uint64_t)(uintptr_t)argv_buf,
        (uint64_t)argv_len, 0);
}

// Vector form uses exactly argument_count non-empty, NUL-terminated strings
// in argv_buf. This preserves whitespace and quoting within each argument.
static inline int sys_exec_handle_vector(uint32_t executable,
                                         const char* argv_buf,
                                         size_t argv_len,
                                         uint16_t argument_count) {
    return (int)neva_arch_syscall4(
        SYS_EXEC, executable, (uint64_t)(uintptr_t)argv_buf,
        (uint64_t)argv_len, argument_count);
}

// Replace the current image and map one bounded, read-only personality-owned
// handoff record at USER_EXEC_INFO_BASE. The kernel treats the record as
// opaque and commits it atomically with argv and close-on-exec handles.
static inline int sys_exec_image(uint32_t executable, const char* argv_buf,
                                 size_t argv_len, uint16_t argument_count,
                                 const void* exec_info,
                                 size_t exec_info_length) {
    return (int)neva_arch_syscall6(
        SYS_EXEC_IMAGE, executable, (uint64_t)(uintptr_t)argv_buf,
        (uint64_t)argv_len, argument_count,
        (uint64_t)(uintptr_t)exec_info, (uint64_t)exec_info_length);
}

// Source-compatibility helper for legacy tests. B9 removed the production
// `vfs` catalog entry, so production process creation uses an explicit
// executable capability and this helper fails closed.
static inline int neva_exec_path_compat(const char* name,
                                        const char* argv_buf,
                                        size_t argv_len) {
    if (!name) return -1;
    uint32_t vfs = neva_catalog_lookup("vfs");
    if (vfs == NEVA_INVALID_HANDLE) return -1;
    uint64_t opened = 0;
    size_t length = 0;
    while (name[length] != '\0' && length < 60U) length++;
    if (name[0] != '/' && length > 0 && length < 60U
        && name[length] == '\0') {
        char prefixed[68] = "/bin/";
        for (size_t index = 0; index <= length; index++) {
            prefixed[5U + index] = name[index];
        }
        opened = sys_rpc(
            vfs, VFS_RPC_OPEN_EXEC, (uint64_t)(uintptr_t)prefixed, 0);
    }
    if (opened == 0 || opened > UINT32_MAX) {
        opened = sys_rpc(
            vfs, VFS_RPC_OPEN_EXEC, (uint64_t)(uintptr_t)name, 0);
    }
    (void)sys_handle_close(vfs);
    uint32_t executable = opened > 0 && opened <= UINT32_MAX
        ? (uint32_t)opened : NEVA_INVALID_HANDLE;
    if (executable == NEVA_INVALID_HANDLE || executable == UINT32_MAX) {
        return -1;
    }
    if (sys_handle_set_flags(executable, HANDLE_FLAG_CLOEXEC)
        != NEVA_STATUS_OK) {
        (void)sys_handle_close(executable);
        return -1;
    }
    int result = sys_exec_handle(executable, argv_buf, argv_len);
    (void)sys_handle_close(executable);
    return result;
}
