#pragma once

#include "arch_user_syscall.h"
#include "neva_abi.h"

#include <stdint.h>

static inline uint32_t sys_ipc_endpoint_create(void) {
    return (uint32_t)neva_arch_syscall0(SYS_IPC_ENDPOINT_CREATE);
}

// Create an IPC console proxy object. The calling process becomes the server.
// Returns a handle number, or -1 on failure.
static inline int64_t sys_create_ipc_console(void) {
    return (int64_t)neva_arch_syscall0(SYS_CREATE_IPC_CONSOLE);
}

// IPC: Send a message to an endpoint capability, optionally transferring a handle.
// Blocks until the target receives (RECV) and replies (REPLY).
// Returns the reply value.
static inline uint64_t sys_ipc_call(uint32_t endpoint, uint32_t method,
                                     uint64_t arg0, uint64_t arg1,
                                     uint32_t transfer_handle) {
    return neva_arch_syscall6(
        SYS_IPC_CALL, endpoint, method, arg0, arg1, transfer_handle, 0);
}

static inline uint64_t sys_ipc_call_handle(uint32_t endpoint, uint32_t method,
                                            uint64_t arg0, uint64_t arg1,
                                            uint32_t transfer_handle,
                                            uint32_t* reply_handle) {
    NevaArchSyscallRet2 ret = neva_arch_syscall_ret2_8(
        SYS_IPC_CALL, endpoint, method, arg0, arg1, transfer_handle, 0, 0, 0);
    if (reply_handle) *reply_handle = (uint32_t)ret.r1;
    return ret.r0;
}

// IPC: Send a message with a data buffer to an endpoint capability.
// buf points to user data of buf_len bytes (max 4088). Writable buffers are
// copied back on reply; read-only buffers are treated as input-only.
static inline uint64_t sys_ipc_call_buf(uint32_t endpoint, uint32_t method,
                                         const void* buf, uint32_t buf_len,
                                         uint64_t arg1,
                                         uint32_t transfer_handle) {
    return neva_arch_syscall6(
        SYS_IPC_CALL, endpoint, method, (uint64_t)(uintptr_t)buf, arg1,
        transfer_handle, buf_len);
}

static inline uint64_t sys_ipc_call_buf_handle(
    uint32_t endpoint, uint32_t method, const void* buf, uint32_t buf_len,
    uint64_t arg1, uint32_t transfer_handle, uint32_t* reply_handle) {
    NevaArchSyscallRet2 ret = neva_arch_syscall_ret2_8(
        SYS_IPC_CALL, endpoint, method, (uint64_t)(uintptr_t)buf, arg1,
        transfer_handle, buf_len, 0, 0);
    if (reply_handle) *reply_handle = (uint32_t)ret.r1;
    return ret.r0;
}

// IPC result from sys_ipc_recv
typedef struct {
    uint32_t from_pid;
    uint32_t method;
    uint64_t arg0;
    uint64_t arg1;
    uint32_t handle;  // Transferred handle (0 = none)
    uint32_t buf_len; // Data buffer length (0 = none)
} IpcMessage;

// IPC: Receive a message. Blocks until a sender calls IPC_CALL to us.
// Fills in the IpcMessage and returns from_pid on success.
static inline uint32_t sys_ipc_recv(IpcMessage* out) {
    NevaArchSyscallRet6 ret;
    neva_arch_syscall_ret6(SYS_IPC_RECV, &ret);
    if (out) {
        out->from_pid = (uint32_t)ret.r0;
        out->method = (uint32_t)ret.r1;
        out->arg0 = ret.r2;
        out->arg1 = ret.r3;
        out->handle = (uint32_t)ret.r4;
        out->buf_len = (uint32_t)ret.r5;
    }
    return (uint32_t)ret.r0;
}

// IPC: Reply to the last received message. Unblocks the sender.
// Optionally transfers a handle back to the caller (0 = none).
// If the callee wrote to USER_IPCBUF_BASE, the kernel copies data back
// to the caller's original buffer before freeing the page.
static inline int sys_ipc_reply(uint64_t retval, uint32_t handle) {
    return (int)neva_arch_syscall2(SYS_IPC_REPLY, retval, handle);
}

// IPC: Non-blocking receive. Returns from_pid on success, (uint64_t)-1 if
// no message is pending. Same register layout as sys_ipc_recv.
static inline uint64_t sys_ipc_poll(IpcMessage* out) {
    NevaArchSyscallRet6 ret;
    neva_arch_syscall_ret6(SYS_IPC_POLL, &ret);
    if (out && ret.r0 != (uint64_t)-1) {
        out->from_pid = (uint32_t)ret.r0;
        out->method = (uint32_t)ret.r1;
        out->arg0 = ret.r2;
        out->arg1 = ret.r3;
        out->handle = (uint32_t)ret.r4;
        out->buf_len = (uint32_t)ret.r5;
    }
    return ret.r0;
}

// Async IPC: Send a message without blocking. Returns slot_id (0-3) or -1.
static inline int64_t sys_ipc_async_call(uint32_t endpoint, uint32_t method,
                                          uint64_t arg0, uint64_t arg1,
                                          uint32_t transfer_handle) {
    return (int64_t)neva_arch_syscall6(
        SYS_IPC_ASYNC_CALL, endpoint, method, arg0, arg1, transfer_handle, 0);
}

// Async IPC with a copied input buffer. Returns slot_id (0-3) or -1.
static inline int64_t sys_ipc_async_call_buf(uint32_t endpoint, uint32_t method,
                                             const void* buf, uint32_t buf_len,
                                             uint64_t arg1,
                                             uint32_t transfer_handle) {
    return (int64_t)neva_arch_syscall6(
        SYS_IPC_ASYNC_CALL, endpoint, method, (uint64_t)(uintptr_t)buf, arg1,
        transfer_handle, buf_len);
}

// Async IPC: Wait for an async reply. Pass -1 to wait for any slot.
// Returns retval for specific slot, or (slot_id << 32 | retval) for any.
static inline uint64_t sys_ipc_wait(int slot_id) {
    return neva_arch_syscall1(SYS_IPC_WAIT, (uint64_t)(int64_t)slot_id);
}
