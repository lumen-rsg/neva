#pragma once

#include "arch_user_syscall.h"
#include "libneva/capability.h"
#include "libneva/rpc_methods.h"
#include "libneva/startup.h"
#include "named.h"
#include "neva_abi.h"
#include "service.h"

#include <stddef.h>
#include <stdint.h>

static inline int64_t sys_factory_create_domain(
    uint32_t factory, const NevaDomainLimitsV1* limits) {
    return (int64_t)sys_rpc(
        factory, PROCESS_FACTORY_RPC_CREATE_DOMAIN,
        (uint64_t)(uintptr_t)limits, sizeof(*limits));
}

static inline int64_t sys_factory_spawn(uint32_t factory,
                                        const void* specification,
                                        size_t size) {
    return (int64_t)sys_rpc(
        factory, PROCESS_FACTORY_RPC_SPAWN,
        (uint64_t)(uintptr_t)specification, size);
}

static inline int64_t sys_factory_derive_user(
    uint32_t factory, const NevaUserFactoryCreateV1* create) {
    return (int64_t)sys_rpc(factory, PROCESS_FACTORY_RPC_DERIVE_USER,
                            (uint64_t)(uintptr_t)create, sizeof(*create));
}

typedef struct {
    NevaStatus status;
    uint64_t value;
    uint32_t handle;
} NevaServiceResult;

static inline NevaServiceResult sys_service_call(
    uint32_t remote, uint32_t method, uint64_t arg0, uint64_t arg1,
    uint32_t transfer_handle, uint32_t payload_length, uint64_t deadline) {
    NevaArchSyscallRet2 ret = neva_arch_syscall_ret2_8(
        SYS_SERVICE_CALL, remote, method, arg0, arg1, transfer_handle,
        payload_length, deadline, 0);
    return (NevaServiceResult){
        .status = (NevaStatus)(int64_t)ret.r0,
        .value = ret.r0,
        .handle = (uint32_t)ret.r1,
    };
}

// Pair transfer is the append-only v1 extension used by methods whose frozen
// request owns two distinct capabilities (for example a block ring and data
// region). Admission moves both handles or neither handle.
static inline NevaServiceResult sys_service_call_pair(
    uint32_t remote, uint32_t method, uint64_t arg0, uint64_t arg1,
    uint32_t transfer_handle, uint32_t second_transfer_handle,
    uint32_t payload_length, uint64_t deadline) {
    NevaArchSyscallRet2 ret = neva_arch_syscall_ret2_8(
        SYS_SERVICE_CALL_PAIR, remote, method, arg0, arg1, transfer_handle,
        payload_length, deadline, second_transfer_handle);
    return (NevaServiceResult){
        .status = (NevaStatus)(int64_t)ret.r0,
        .value = ret.r0,
        .handle = (uint32_t)ret.r1,
    };
}

static inline int64_t sys_service_async_call(
    uint32_t remote, uint32_t method, uint64_t arg0, uint64_t arg1,
    uint32_t transfer_handle, uint32_t payload_length, uint64_t deadline) {
    return (int64_t)neva_arch_syscall7(
        SYS_SERVICE_ASYNC_CALL, remote, method, arg0, arg1, transfer_handle,
        payload_length, deadline);
}

static inline int64_t sys_service_async_pair(
    uint32_t remote, uint32_t method, uint64_t arg0, uint64_t arg1,
    uint32_t transfer_handle, uint32_t second_transfer_handle,
    uint32_t payload_length, uint64_t deadline) {
    return (int64_t)neva_arch_syscall8(
        SYS_SERVICE_ASYNC_PAIR, remote, method, arg0, arg1, transfer_handle,
        payload_length, deadline, second_transfer_handle);
}

typedef struct {
    NevaStatus status;
    uint64_t invocation;
    uint32_t method;
    uint64_t arg0;
    uint64_t arg1;
    uint32_t payload_length;
    uint32_t handle;
    uint32_t second_handle;
    uint32_t caller_pid;
    uint32_t caller_tgid;
    uint16_t caller_euid;
    uint16_t caller_egid;
    uint32_t object_type;
    uint64_t interface_id;
    uint64_t object_id;
} NevaServiceInvocation;

static inline NevaServiceInvocation sys_service_decode_invocation(
    const NevaArchSyscallRet13* ret) {
    uint32_t caller_pid = (uint32_t)ret->r[7];
    uint32_t caller_tgid = neva_service_meta_caller_tgid(ret->r[12], caller_pid);
    return (NevaServiceInvocation){
        .status = (NevaStatus)(int64_t)ret->r[0],
        .invocation = ret->r[1],
        .method = (uint32_t)ret->r[2],
        .arg0 = ret->r[3],
        .arg1 = ret->r[4],
        .payload_length = (uint32_t)ret->r[5],
        .handle = (uint32_t)ret->r[6],
        .second_handle = (uint32_t)ret->r[8],
        .caller_pid = caller_pid,
        .caller_tgid = caller_tgid,
        .caller_euid = (uint16_t)((ret->r[12] >> NEVA_SERVICE_META_EUID_SHIFT)
                                  & NEVA_SERVICE_META_EGID_MASK),
        .caller_egid = (uint16_t)(ret->r[12] & NEVA_SERVICE_META_EGID_MASK),
        .object_type = (uint32_t)ret->r[11],
        .interface_id = ret->r[9],
        .object_id = ret->r[10],
    };
}

static inline NevaServiceInvocation sys_service_recv(uint32_t binding,
                                                       uint64_t deadline) {
    for (;;) {
        NevaArchSyscallRet13 ret;
        neva_arch_syscall_ret13(SYS_SERVICE_RECV, binding, deadline, &ret);
        if ((NevaStatus)(int64_t)ret.r[0] == NEVA_STATUS_OK && ret.r[1] == 0) {
            continue;
        }
        return sys_service_decode_invocation(&ret);
    }
}

static inline NevaServiceInvocation sys_service_recv_or_wake(
    uint32_t binding, uint64_t deadline) {
    NevaArchSyscallRet13 ret;
    neva_arch_syscall_ret13(SYS_SERVICE_RECV, binding, deadline, &ret);
    if ((NevaStatus)(int64_t)ret.r[0] == NEVA_STATUS_OK && ret.r[1] == 0) {
        return (NevaServiceInvocation){ .status = NEVA_STATUS_WOULD_BLOCK };
    }
    return sys_service_decode_invocation(&ret);
}

static inline NevaStatus sys_service_reply(uint32_t binding,
                                            uint64_t invocation,
                                            uint64_t result,
                                            uint32_t reply_handle) {
    return (NevaStatus)(int64_t)neva_arch_syscall4(
        SYS_SERVICE_REPLY, binding, invocation, result, reply_handle);
}

static inline NevaServiceResult sys_service_wait(uint64_t slot,
                                                  uint64_t deadline) {
    NevaArchSyscallRet3 ret;
    neva_arch_syscall_ret3(SYS_SERVICE_WAIT, slot, deadline, 0, &ret);
    return (NevaServiceResult){
        .status = (int64_t)ret.r0 < 0
            ? (NevaStatus)(int64_t)ret.r0 : NEVA_STATUS_OK,
        .value = ret.r1,
        .handle = (uint32_t)ret.r2,
    };
}

// Bootstrap init publishes the exact owner-bound `named` catalog slot.
static inline int sys_ns_register(const char* name, uint32_t handle,
                                  uint32_t rights) {
    return (int)neva_arch_syscall3(
        SYS_NS_REGISTER, (uint64_t)(uintptr_t)name, handle, rights);
}

// Acquire the exact `named` bootstrap slot. Every other name fails.
static inline uint32_t sys_ns_lookup(const char* name) {
    return (uint32_t)neva_arch_syscall1(
        SYS_NS_LOOKUP, (uint64_t)(uintptr_t)name);
}

// EL0 catalog discovery. The kernel exposes only the fixed bootstrap catalog;
// all name policy and object selection live in supervised named.
static inline uint32_t neva_catalog_lookup(const char* name) {
    if (!name) return NEVA_INVALID_HANDLE;
    size_t length = 0;
    while (name[length] != '\0' && length <= NEVA_NAMED_NAME_MAX) length++;
    if (length == 0 || length > NEVA_NAMED_NAME_MAX) {
        return NEVA_INVALID_HANDLE;
    }
    NevaStartupHandleV1 record;
    int startup_catalog = neva_startup_find("catalog", &record)
        == NEVA_STATUS_OK;
    uint32_t catalog = startup_catalog ? record.handle : sys_ns_lookup("named");
    if (catalog == NEVA_INVALID_HANDLE) return NEVA_INVALID_HANDLE;
    NevaServiceResult result = sys_service_call(
        catalog, NAMED_RPC_LOOKUP, (uint64_t)(uintptr_t)name, 0,
        NEVA_INVALID_HANDLE, (uint32_t)length + 1U, NEVA_DEADLINE_INFINITE);
    if (!startup_catalog) (void)sys_handle_close(catalog);
    return result.status == NEVA_STATUS_OK ? result.handle
                                           : NEVA_INVALID_HANDLE;
}

static inline uint32_t neva_service_resolve(const char* name) {
    uint32_t activation = neva_catalog_lookup(name);
    if (activation == NEVA_INVALID_HANDLE) return NEVA_INVALID_HANDLE;
    NevaServiceResult result = sys_service_call(
        activation, SERVICE_ACTIVATION_RPC_RESOLVE, 0, 0,
        NEVA_INVALID_HANDLE, 0, NEVA_DEADLINE_INFINITE);
    (void)sys_handle_close(activation);
    return result.status == NEVA_STATUS_OK ? result.handle
                                           : NEVA_INVALID_HANDLE;
}

static inline uint32_t neva_activation_bind(void) {
    NevaStartupHandleV1 activation_record;
    NevaStartupHandleV1 domain_record;
    if (neva_startup_find("activation", &activation_record) != NEVA_STATUS_OK
        || activation_record.object_type != NEVA_OBJECT_TYPE_SERVICE_PORT
        || neva_startup_find("domain", &domain_record) != NEVA_STATUS_OK
        || domain_record.object_type != NEVA_OBJECT_TYPE_SERVICE_DOMAIN) {
        return NEVA_INVALID_HANDLE;
    }
    NevaServicePortInfoV1 info;
    if ((NevaStatus)(int64_t)sys_rpc(
            activation_record.handle, SERVICE_PORT_RPC_QUERY,
            (uint64_t)(uintptr_t)&info, sizeof(info)) != NEVA_STATUS_OK) {
        return NEVA_INVALID_HANDLE;
    }
    NevaServicePortBindV1 bind = {
        .magic = NEVA_SERVICE_BIND_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(bind),
        .expected_generation = info.generation,
        .domain_handle = domain_record.handle,
    };
    int64_t result = (int64_t)sys_rpc(
        activation_record.handle, SERVICE_PORT_RPC_BIND,
        (uint64_t)(uintptr_t)&bind, sizeof(bind));
    return result > 0 && result <= UINT32_MAX ? (uint32_t)result
                                              : NEVA_INVALID_HANDLE;
}

static inline void neva_activation_serve_once(uint32_t binding,
                                               uint32_t endpoint,
                                               uint64_t deadline) {
    if (!binding || !endpoint) return;
    NevaServiceInvocation invocation = sys_service_recv(binding, deadline);
    if (invocation.status != NEVA_STATUS_OK) return;
    if (invocation.method != SERVICE_ACTIVATION_RPC_RESOLVE) {
        (void)sys_service_reply(
            binding, invocation.invocation,
            (uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED, 0);
        return;
    }
    uint32_t duplicate = sys_handle_dup(
        endpoint, HANDLE_RIGHT_WRITE | HANDLE_RIGHT_TRANSFER);
    if (!duplicate) {
        (void)sys_service_reply(
            binding, invocation.invocation,
            (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY, 0);
        return;
    }
    NevaStatus status = sys_service_reply(
        binding, invocation.invocation, NEVA_STATUS_OK, duplicate);
    if (status != NEVA_STATUS_OK) (void)sys_handle_close(duplicate);
}
