//
// libneva — Minimal user-space syscall wrappers for Neva OS
//
// Header-only library. Include in user applications to access kernel services.
//

#pragma once
#include <stdint.h>
#include <stddef.h>
#include "arch/primitives.h"
#include "neva_abi.h"
#include "named.h"
#include "pager.h"
#include "job_control.h"
#include "service.h"
#include "logical_device.h"
#include "system.h"
#include "session_control.h"
#include "tty.h"

// ============================================================================
// RPC Method Numbers (mirrored from kernel port headers)
// ============================================================================

// Console RPC methods (ports/console.h)
#define CONSOLE_RPC_PUTC        1   // arg0 = char
#define CONSOLE_RPC_PRINT       2   // arg0 = string pointer
#define CONSOLE_RPC_GETC        3   // returns char (0 if none)
#define CONSOLE_RPC_SET_CURSOR  4   // arg0 = row, arg1 = col
#define CONSOLE_RPC_GET_CURSOR  5   // returns (row << 32) | col
#define CONSOLE_RPC_GET_SIZE    6   // returns (rows << 32) | cols
#define CONSOLE_RPC_CLEAR       7   // clears entire screen
#define CONSOLE_RPC_CLEAR_LINE  8   // arg0: 0=cursor-to-EOL, 1=whole-line
#define CONSOLE_RPC_PUT_AT      9   // arg0 = char, arg1 = (row << 16) | col
#define CONSOLE_RPC_SHOW_CURSOR 10  // arg0: 1=show, 0=hide
#define CONSOLE_RPC_DUP_READ_EVENT 11 // returns a read Event capability
#define CONSOLE_RPC_REGISTER_READ_EVENT 12 // admin: arg0 = writable Event

// Navigation key codes (produced by kernel input driver)
#define NEVA_KEY_UP    0x80
#define NEVA_KEY_DOWN  0x81
#define NEVA_KEY_LEFT  0x82
#define NEVA_KEY_RIGHT 0x83

// System diagnostics shape is canonical in ports/system.h.
#define SYSTEM_INPUT_STATS_WORDS 8

// Framebuffer device RPC methods (ports/fb.h)
#define FB_RPC_GET_INFO  1   // returns (width << 32) | height
#define FB_RPC_MAP       2   // returns SHM handle wrapping framebuffer
#define FB_RPC_FLUSH     3   // arg0=x, arg1=y, arg2=(w<<16)|h

// Input device RPC methods (ports/input.h)
#define INPUT_RPC_GET_RAW   10  // arg0=buf_ptr, arg1=max_count -> event count

// Input event types and constants (mirrored from ports/input.h)
typedef struct {
    uint16_t type;
    uint16_t code;
    uint32_t value;
} NevaInputEvent;

#define NEVA_EV_KEY    0x01
#define NEVA_EV_REL    0x02
#define NEVA_REL_X     0x00
#define NEVA_REL_Y     0x01
#define NEVA_REL_WHEEL 0x08
#define NEVA_BTN_LEFT     0x110
#define NEVA_BTN_RIGHT    0x111
#define NEVA_BTN_MIDDLE   0x112

// VFS RPC methods (ports/vfs.h)
#define VFS_RPC_OPEN    1   // arg0 = path -> returns file handle
#define VFS_RPC_LIST    2   // arg0 = buf, arg1 = size, arg2 = subpath -> bytes written
#define VFS_RPC_CREATE  3   // arg0 = path, arg1 = mode (0 means 0644) -> handle or -1
#define VFS_RPC_UNLINK  4   // arg0 = path -> 0 or -1
#define VFS_RPC_MKDIR   5   // arg0 = path -> 0 or -1
#define VFS_RPC_RMDIR   6   // arg0 = path -> 0 or -1
#define VFS_RPC_RENAME  7   // arg0 = old_path, arg1 = new_path -> 0 or -1
#define VFS_RPC_LINK    8   // arg0 = existing_path, arg1 = new_path -> 0 or -1
#define VFS_RPC_OPEN_EXEC 9 // arg0 = path -> executable file handle or error

// File RPC methods (ports/vfs.h)
#define FILE_RPC_READ   1   // arg0 = buf, arg1 = max_size -> bytes read
#define FILE_RPC_WRITE  2   // arg0 = buf, arg1 = size -> bytes written
#define FILE_RPC_CLOSE  3
#define FILE_RPC_SIZE   4   // -> file size
#define FILE_RPC_SEEK   5   // arg0 = position -> new position
#define FILE_RPC_STAT   6   // -> {mode, uid, gid, size, flags} packed
#define FILE_RPC_CHMOD  7   // arg0 = new_mode -> 0 or -1
#define FILE_RPC_CHOWN  8   // arg0 = uid, arg1 = gid -> 0 or -1
#define FILE_RPC_IO_MAX 4096U

// Net RPC methods (ports/net.h)
#define NET_RPC_SEND       1   // arg0 = buf_ptr, arg1 = buf_len
#define NET_RPC_RECV       2   // arg0 = buf_ptr, arg1 = buf_size
#define NET_RPC_GET_MAC    3   // arg0 = mac_out_ptr (6 bytes)
#define NET_RPC_GET_STATUS 4   // returns link status byte

static inline uint64_t sys_rpc(uint32_t handle, uint32_t method,
                                uint64_t arg0, uint64_t arg1) {
    register uint64_t x0 __asm__("x0") = handle;
    register uint64_t x1 __asm__("x1") = method;
    register uint64_t x2 __asm__("x2") = arg0;
    register uint64_t x3 __asm__("x3") = arg1;
    register uint64_t x4 __asm__("x4") = 0; // arg2 unused
    register uint64_t x8 __asm__("x8") = SYS_RPC;
    __asm__ volatile("svc #0" : "+r"(x0)
        : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x8) : "memory");
    return x0;
}

// Extended RPC with arg2 (passed via x4) for path-based VFS operations.
static inline uint64_t sys_rpc5(uint32_t handle, uint32_t method,
                                 uint64_t arg0, uint64_t arg1, uint64_t arg2) {
    register uint64_t x0 __asm__("x0") = handle;
    register uint64_t x1 __asm__("x1") = method;
    register uint64_t x2 __asm__("x2") = arg0;
    register uint64_t x3 __asm__("x3") = arg1;
    register uint64_t x4 __asm__("x4") = arg2;
    register uint64_t x8 __asm__("x8") = SYS_RPC;
    __asm__ volatile("svc #0" : "+r"(x0)
        : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x8) : "memory");
    return x0;
}

// Validate and resolve the immutable capability-native startup page. Callers
// that opt into this ABI fail closed on a missing or duplicate name; they never
// substitute a fixed slot.
static inline NevaStatus neva_startup_find(const char* name,
                                           NevaStartupHandleV1* output) {
    if (!name || !output) return NEVA_STATUS_INVALID_ARGUMENT;
    size_t wanted = 0;
    while (name[wanted] != '\0' && wanted <= NEVA_BOOTSTRAP_NAME_MAX) wanted++;
    if (wanted == 0 || wanted > NEVA_BOOTSTRAP_NAME_MAX) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    const NevaStartupInfoV1* info =
        (const NevaStartupInfoV1*)(uintptr_t)USER_STARTUP_INFO_BASE;
    if (info->magic != NEVA_STARTUP_INFO_MAGIC
        || info->version != NEVA_SERVICE_ABI_VERSION
        || info->header_size != sizeof(*info)
        || info->total_size < sizeof(*info)
        || info->total_size > USER_PAGE_SIZE
        || info->handle_count > NEVA_STARTUP_MAX_HANDLES
        || info->string_bytes > NEVA_STARTUP_MAX_STRING_BYTES
        || (info->flags & ~NEVA_STARTUP_FLAGS_MASK) != 0 || info->reserved != 0
        || info->handles_offset != sizeof(*info)
        || info->strings_offset
               != info->handles_offset
                    + info->handle_count * sizeof(NevaStartupHandleV1)
        || info->total_size != info->strings_offset + info->string_bytes) {
        return NEVA_STATUS_BAD_STATE;
    }
    const NevaStartupHandleV1* records =
        (const NevaStartupHandleV1*)((const uint8_t*)info
                                    + info->handles_offset);
    const uint8_t* strings = (const uint8_t*)info + info->strings_offset;
    int found = -1;
    for (uint16_t i = 0; i < info->handle_count; i++) {
        const NevaStartupHandleV1* record = &records[i];
        if (record->handle == NEVA_INVALID_HANDLE || record->rights == 0
            || (record->rights & ~HANDLE_RIGHT_KNOWN_MASK) != 0
            || (record->flags & ~HANDLE_FLAGS_MASK) != 0 || record->reserved != 0
            || record->name_length == 0
            || record->name_length > NEVA_BOOTSTRAP_NAME_MAX
            || record->name_offset > info->string_bytes
            || record->name_length > info->string_bytes - record->name_offset
            || record->object_type == 0
            || record->object_type > NEVA_OBJECT_TYPE_PTY_SLAVE) {
            return NEVA_STATUS_BAD_STATE;
        }
        int match = record->name_length == wanted;
        for (uint16_t j = 0; j < record->name_length; j++) {
            uint8_t byte = strings[record->name_offset + j];
            int valid = (byte >= 'A' && byte <= 'Z')
                || (byte >= 'a' && byte <= 'z')
                || (byte >= '0' && byte <= '9') || byte == '.'
                || byte == '_' || byte == '-';
            if (!valid) return NEVA_STATUS_BAD_STATE;
            if (match && byte != (uint8_t)name[j]) match = 0;
        }
        for (uint16_t old = 0; old < i; old++) {
            if (records[old].name_length != record->name_length) continue;
            int duplicate = 1;
            for (uint16_t j = 0; j < record->name_length; j++) {
                if (strings[records[old].name_offset + j]
                    != strings[record->name_offset + j]) {
                    duplicate = 0;
                }
            }
            if (duplicate) return NEVA_STATUS_ALREADY_EXISTS;
        }
        if (match) {
            if (found >= 0) return NEVA_STATUS_ALREADY_EXISTS;
            found = i;
        }
    }
    if (found < 0) return NEVA_STATUS_NOT_FOUND;
    *output = records[found];
    return NEVA_STATUS_OK;
}

static inline int64_t sys_factory_create_domain(
    uint32_t factory, const NevaDomainLimitsV1* limits) {
    return (int64_t)sys_rpc(factory, PROCESS_FACTORY_RPC_CREATE_DOMAIN,
                            (uint64_t)(uintptr_t)limits, sizeof(*limits));
}

static inline int64_t sys_factory_spawn(uint32_t factory,
                                        const void* specification,
                                        size_t size) {
    return (int64_t)sys_rpc(factory, PROCESS_FACTORY_RPC_SPAWN,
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
    register uint64_t x0 __asm__("x0") = remote;
    register uint64_t x1 __asm__("x1") = method;
    register uint64_t x2 __asm__("x2") = arg0;
    register uint64_t x3 __asm__("x3") = arg1;
    register uint64_t x4 __asm__("x4") = transfer_handle;
    register uint64_t x5 __asm__("x5") = payload_length;
    register uint64_t x6 __asm__("x6") = deadline;
    register uint64_t x8 __asm__("x8") = SYS_SERVICE_CALL;
    __asm__ volatile("svc #0" : "+r"(x0), "+r"(x1)
        : "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x6), "r"(x8)
        : "memory");
    return (NevaServiceResult){
        .status = (NevaStatus)(int64_t)x0,
        .value = x0,
        .handle = (uint32_t)x1,
    };
}

// Pair transfer is the append-only v1 extension used by methods whose frozen
// request owns two distinct capabilities (for example a block ring and data
// region). Admission moves both handles or neither handle.
static inline NevaServiceResult sys_service_call_pair(
    uint32_t remote, uint32_t method, uint64_t arg0, uint64_t arg1,
    uint32_t transfer_handle, uint32_t second_transfer_handle,
    uint32_t payload_length, uint64_t deadline) {
    register uint64_t x0 __asm__("x0") = remote;
    register uint64_t x1 __asm__("x1") = method;
    register uint64_t x2 __asm__("x2") = arg0;
    register uint64_t x3 __asm__("x3") = arg1;
    register uint64_t x4 __asm__("x4") = transfer_handle;
    register uint64_t x5 __asm__("x5") = payload_length;
    register uint64_t x6 __asm__("x6") = deadline;
    register uint64_t x7 __asm__("x7") = second_transfer_handle;
    register uint64_t x8 __asm__("x8") = SYS_SERVICE_CALL_PAIR;
    __asm__ volatile("svc #0" : "+r"(x0), "+r"(x1)
        : "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x6), "r"(x7),
          "r"(x8) : "memory");
    return (NevaServiceResult){
        .status = (NevaStatus)(int64_t)x0,
        .value = x0,
        .handle = (uint32_t)x1,
    };
}

static inline int64_t sys_service_async_call(
    uint32_t remote, uint32_t method, uint64_t arg0, uint64_t arg1,
    uint32_t transfer_handle, uint32_t payload_length, uint64_t deadline) {
    register uint64_t x0 __asm__("x0") = remote;
    register uint64_t x1 __asm__("x1") = method;
    register uint64_t x2 __asm__("x2") = arg0;
    register uint64_t x3 __asm__("x3") = arg1;
    register uint64_t x4 __asm__("x4") = transfer_handle;
    register uint64_t x5 __asm__("x5") = payload_length;
    register uint64_t x6 __asm__("x6") = deadline;
    register uint64_t x8 __asm__("x8") = SYS_SERVICE_ASYNC_CALL;
    __asm__ volatile("svc #0" : "+r"(x0)
        : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x6),
          "r"(x8) : "memory");
    return (int64_t)x0;
}

static inline int64_t sys_service_async_pair(
    uint32_t remote, uint32_t method, uint64_t arg0, uint64_t arg1,
    uint32_t transfer_handle, uint32_t second_transfer_handle,
    uint32_t payload_length, uint64_t deadline) {
    register uint64_t x0 __asm__("x0") = remote;
    register uint64_t x1 __asm__("x1") = method;
    register uint64_t x2 __asm__("x2") = arg0;
    register uint64_t x3 __asm__("x3") = arg1;
    register uint64_t x4 __asm__("x4") = transfer_handle;
    register uint64_t x5 __asm__("x5") = payload_length;
    register uint64_t x6 __asm__("x6") = deadline;
    register uint64_t x7 __asm__("x7") = second_transfer_handle;
    register uint64_t x8 __asm__("x8") = SYS_SERVICE_ASYNC_PAIR;
    __asm__ volatile("svc #0" : "+r"(x0)
        : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x6),
          "r"(x7), "r"(x8) : "memory");
    return (int64_t)x0;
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
    uint32_t object_type;
    uint64_t interface_id;
    uint64_t object_id;
} NevaServiceInvocation;

static inline NevaServiceInvocation sys_service_recv(uint32_t binding,
                                                       uint64_t deadline) {
    for (;;) {
        register uint64_t x0 __asm__("x0") = binding;
        register uint64_t x1 __asm__("x1") = deadline;
        register uint64_t x2 __asm__("x2") = 0;
        register uint64_t x3 __asm__("x3") = 0;
        register uint64_t x4 __asm__("x4") = 0;
        register uint64_t x5 __asm__("x5") = 0;
        register uint64_t x6 __asm__("x6") = 0;
        register uint64_t x7 __asm__("x7") = 0;
        register uint64_t x8 __asm__("x8") = SYS_SERVICE_RECV;
        register uint64_t x9 __asm__("x9") = 0;
        register uint64_t x10 __asm__("x10") = 0;
        register uint64_t x11 __asm__("x11") = 0;
        __asm__ volatile("svc #0"
            : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4),
              "+r"(x5), "+r"(x6), "+r"(x7), "+r"(x8), "+r"(x9),
              "+r"(x10), "+r"(x11)
            : : "memory");
        if ((NevaStatus)(int64_t)x0 == NEVA_STATUS_OK && x1 == 0) continue;
        return (NevaServiceInvocation){
            .status = (NevaStatus)(int64_t)x0,
            .invocation = x1,
            .method = (uint32_t)x2,
            .arg0 = x3,
            .arg1 = x4,
            .payload_length = (uint32_t)x5,
            .handle = (uint32_t)x6,
            .second_handle = (uint32_t)x8,
            .caller_pid = (uint32_t)x7,
            .object_type = (uint32_t)x11,
            .interface_id = x9,
            .object_id = x10,
        };
    }
}

static inline NevaStatus sys_service_reply(uint32_t binding,
                                            uint64_t invocation,
                                            uint64_t result,
                                            uint32_t reply_handle) {
    register uint64_t x0 __asm__("x0") = binding;
    register uint64_t x1 __asm__("x1") = invocation;
    register uint64_t x2 __asm__("x2") = result;
    register uint64_t x3 __asm__("x3") = reply_handle;
    register uint64_t x8 __asm__("x8") = SYS_SERVICE_REPLY;
    __asm__ volatile("svc #0" : "+r"(x0)
        : "r"(x1), "r"(x2), "r"(x3), "r"(x8) : "memory");
    return (NevaStatus)(int64_t)x0;
}

static inline NevaServiceResult sys_service_wait(uint64_t slot,
                                                  uint64_t deadline) {
    register uint64_t x0 __asm__("x0") = slot;
    register uint64_t x1 __asm__("x1") = deadline;
    register uint64_t x2 __asm__("x2") = 0;
    register uint64_t x8 __asm__("x8") = SYS_SERVICE_WAIT;
    __asm__ volatile("svc #0" : "+r"(x0), "+r"(x1), "+r"(x2)
        : "r"(x8) : "memory");
    return (NevaServiceResult){
        .status = (int64_t)x0 < 0 ? (NevaStatus)(int64_t)x0 : NEVA_STATUS_OK,
        .value = x1,
        .handle = (uint32_t)x2,
    };
}

static inline int sys_handle_close(uint32_t handle) {
    register uint64_t x0 __asm__("x0") = handle;
    register uint64_t x8 __asm__("x8") = SYS_HANDLE_CLOSE;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8) : "memory");
    return (int)x0;
}

static inline int64_t sys_handle_get_flags(uint32_t handle) {
    register uint64_t x0 __asm__("x0") = handle;
    register uint64_t x8 __asm__("x8") = SYS_HANDLE_GET_FLAGS;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8) : "memory");
    return (int64_t)x0;
}

static inline NevaStatus sys_handle_set_flags(uint32_t handle,
                                               uint32_t flags) {
    register uint64_t x0 __asm__("x0") = handle;
    register uint64_t x1 __asm__("x1") = flags;
    register uint64_t x8 __asm__("x8") = SYS_HANDLE_SET_FLAGS;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x8) : "memory");
    return (NevaStatus)(int64_t)x0;
}

static inline uint32_t sys_handle_dup(uint32_t handle, uint32_t rights) {
    register uint64_t x0 __asm__("x0") = handle;
    register uint64_t x1 __asm__("x1") = rights;
    register uint64_t x8 __asm__("x8") = SYS_HANDLE_DUP;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x8) : "memory");
    return (uint32_t)x0;
}

static inline uint32_t sys_ipc_endpoint_create(void) {
    register uint64_t x0 __asm__("x0");
    register uint64_t x8 __asm__("x8") = SYS_IPC_ENDPOINT_CREATE;
    __asm__ volatile("svc #0" : "=r"(x0) : "r"(x8) : "memory");
    return (uint32_t)x0;
}

static inline uint32_t sys_credential_mint(uint32_t authority,
                                           uint32_t target_pid,
                                           uint16_t uid, uint16_t gid) {
    register uint64_t x0 __asm__("x0") = authority;
    register uint64_t x1 __asm__("x1") = target_pid;
    register uint64_t x2 __asm__("x2") = ((uint64_t)uid << 16) | gid;
    register uint64_t x8 __asm__("x8") = SYS_CREDENTIAL_MINT;
    __asm__ volatile("svc #0" : "+r"(x0)
        : "r"(x1), "r"(x2), "r"(x8) : "memory");
    return (uint32_t)x0;
}

static inline int sys_credential_apply(uint32_t token) {
    register uint64_t x0 __asm__("x0") = token;
    register uint64_t x8 __asm__("x8") = SYS_CREDENTIAL_APPLY;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8) : "memory");
    return (int)x0;
}

// Spawn delegates a send endpoint for the parent in this fixed bootstrap slot.
#define NEVA_PARENT_ENDPOINT 4U

static inline void sys_yield(void) {
    register uint64_t x8 __asm__("x8") = SYS_YIELD;
    __asm__ volatile("svc #0" : : "r"(x8) : "memory");
}

// Retired pathname ABI. Production kernels return NEVA_STATUS_NOT_SUPPORTED.
static inline uint64_t sys_spawn_argv(const char* name, const char* argv_buf,
                                       size_t argv_len) {
    register uint64_t x0 __asm__("x0") = (uint64_t)name;
    register uint64_t x1 __asm__("x1") = (uint64_t)argv_buf;
    register uint64_t x2 __asm__("x2") = (uint64_t)argv_len;
    register uint64_t x8 __asm__("x8") = SYS_SPAWN;
    __asm__ volatile("svc #0" : "+r"(x0)
        : "r"(x1), "r"(x2), "r"(x8) : "memory");
    return x0;
}

static inline uint64_t sys_spawn(const char* name) {
    return sys_spawn_argv(name, NULL, 0);
}

static inline void __attribute__((noreturn)) sys_exit(int code) {
    register uint64_t x0 __asm__("x0") = (uint64_t)(int64_t)code;
    register uint64_t x8 __asm__("x8") = SYS_EXIT;
    __asm__ volatile("svc #0" : : "r"(x0), "r"(x8) : "memory");
    __builtin_unreachable();
}

static inline uint32_t sys_getpid(void) {
    register uint64_t x8 __asm__("x8") = SYS_GETPID;
    __asm__ volatile("svc #0" : : "r"(x8) : "memory");
    register uint64_t x0 __asm__("x0");
    __asm__ volatile("" : "=r"(x0));
    return (uint32_t)x0;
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
    register uint64_t x0 __asm__("x0") = selector;
    register uint64_t x1 __asm__("x1") = options;
    register uint64_t x2 __asm__("x2") = deadline_ns;
    register uint64_t x3 __asm__("x3") = 0;
    register uint64_t x4 __asm__("x4") = 0;
    register uint64_t x8 __asm__("x8") = SYS_WAIT;
    __asm__ volatile("svc #0"
        : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4)
        : "r"(x8) : "memory");
    NevaWaitResult result = {
        .status = (NevaStatus)(int64_t)x0,
        .child_pid = (uint32_t)x1,
        .exit_status = (int32_t)x2,
        .kind = (WaitKind)x3,
        .termination_signal = (uint32_t)x4,
    };
    return result;
}

static inline NevaWaitResult sys_wait_capability(
    uint32_t selector, uint32_t options, uint64_t deadline_ns) {
    register uint64_t x0 __asm__("x0") = selector;
    register uint64_t x1 __asm__("x1") = options;
    register uint64_t x2 __asm__("x2") = deadline_ns;
    register uint64_t x3 __asm__("x3") = 0;
    register uint64_t x4 __asm__("x4") = 0;
    register uint64_t x8 __asm__("x8") = SYS_WAIT_CAPABILITY;
    __asm__ volatile("svc #0"
        : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4)
        : "r"(x8) : "memory");
    NevaWaitResult result = {
        .status = (NevaStatus)(int64_t)x0,
        .child_pid = (uint32_t)x1,
        .exit_status = (int32_t)x2,
        .kind = (WaitKind)x3,
        .termination_signal = (uint32_t)x4,
    };
    return result;
}

static inline int sys_wait(uint32_t pid) {
    NevaWaitResult result = sys_wait_raw(
        pid, WAIT_REPORT_EXITED, NEVA_DEADLINE_INFINITE);
    return result.status == NEVA_STATUS_OK ? result.exit_status : result.status;
}

static inline NevaStatus sys_byte_stream_create(uint32_t* reader, uint32_t* writer) {
    register uint64_t x0 __asm__("x0") = 0;
    register uint64_t x1 __asm__("x1") = 0;
    register uint64_t x2 __asm__("x2") = 0;
    register uint64_t x8 __asm__("x8") = SYS_BYTE_STREAM_CREATE;
    __asm__ volatile("svc #0" : "+r"(x0), "+r"(x1), "+r"(x2) : "r"(x8) : "memory");
    if (reader) *reader = (uint32_t)x1;
    if (writer) *writer = (uint32_t)x2;
    return (NevaStatus)(int64_t)x0;
}

static inline int64_t sys_event_create(uint64_t initial_count,
                                       uint64_t maximum_count) {
    register uint64_t x0 __asm__("x0") = initial_count;
    register uint64_t x1 __asm__("x1") = maximum_count;
    register uint64_t x2 __asm__("x2") = 0;
    register uint64_t x8 __asm__("x8") = SYS_EVENT_CREATE;
    __asm__ volatile("svc #0" : "+r"(x0)
        : "r"(x1), "r"(x2), "r"(x8) : "memory");
    return (int64_t)x0;
}

static inline NevaStatus sys_event_signal(uint32_t handle, uint64_t count) {
    register uint64_t x0 __asm__("x0") = handle;
    register uint64_t x1 __asm__("x1") = count;
    register uint64_t x8 __asm__("x8") = SYS_EVENT_SIGNAL;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x8) : "memory");
    return (NevaStatus)(int64_t)x0;
}

static inline NevaStatus sys_event_wait(uint32_t handle, uint64_t deadline_ns,
                                        uint32_t flags) {
    register uint64_t x0 __asm__("x0") = handle;
    register uint64_t x1 __asm__("x1") = deadline_ns;
    register uint64_t x2 __asm__("x2") = flags;
    register uint64_t x8 __asm__("x8") = SYS_EVENT_WAIT;
    __asm__ volatile("svc #0" : "+r"(x0)
        : "r"(x1), "r"(x2), "r"(x8) : "memory");
    return (NevaStatus)(int64_t)x0;
}

static inline NevaStatus sys_event_wait_epoch(uint32_t handle, uint64_t deadline_ns,
                                              uint64_t epoch) {
    register uint64_t x0 __asm__("x0") = handle;
    register uint64_t x1 __asm__("x1") = deadline_ns;
    register uint64_t x2 __asm__("x2") = EVENT_WAIT_SIGNAL_EPOCH;
    register uint64_t x3 __asm__("x3") = epoch;
    register uint64_t x8 __asm__("x8") = SYS_EVENT_WAIT;
    __asm__ volatile("svc #0" : "+r"(x0)
        : "r"(x1), "r"(x2), "r"(x3), "r"(x8) : "memory");
    return (NevaStatus)(int64_t)x0;
}

static inline void* sys_sbrk(intptr_t increment) {
    register uint64_t x0 __asm__("x0") = (uint64_t)increment;
    register uint64_t x8 __asm__("x8") = SYS_SBRK;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8) : "memory");
    return (void*)x0;
}

#define NEVA_MAP_FAILED ((void*)(uintptr_t)-1)

static inline int64_t sys_mmap_raw(void* hint, size_t length, VmProt prot,
                                   uint32_t map_flags, uint32_t object_handle,
                                   uint64_t offset) {
    register uint64_t x0 __asm__("x0") = (uint64_t)(uintptr_t)hint;
    register uint64_t x1 __asm__("x1") = length;
    register uint64_t x2 __asm__("x2") = (uint32_t)prot;
    register uint64_t x3 __asm__("x3") = map_flags;
    register uint64_t x4 __asm__("x4") = object_handle;
    register uint64_t x5 __asm__("x5") = offset;
    register uint64_t x8 __asm__("x8") = SYS_MMAP;
    __asm__ volatile("svc #0" : "+r"(x0)
        : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x8)
        : "memory");
    return (int64_t)x0;
}

static inline void* sys_mmap(void* hint, size_t length, VmProt prot,
                             uint32_t map_flags, uint32_t object_handle,
                             uint64_t offset) {
    int64_t result = sys_mmap_raw(hint, length, prot, map_flags,
                                  object_handle, offset);
    return result < 0 ? NEVA_MAP_FAILED : (void*)(uintptr_t)result;
}

static inline NevaStatus sys_munmap(void* address, size_t length) {
    register uint64_t x0 __asm__("x0") = (uint64_t)(uintptr_t)address;
    register uint64_t x1 __asm__("x1") = length;
    register uint64_t x8 __asm__("x8") = SYS_MUNMAP;
    __asm__ volatile("svc #0" : "+r"(x0)
        : "r"(x1), "r"(x8) : "memory");
    return (NevaStatus)(int64_t)x0;
}

static inline NevaStatus sys_mprotect(void* address, size_t length,
                                      VmProt prot) {
    register uint64_t x0 __asm__("x0") = (uint64_t)(uintptr_t)address;
    register uint64_t x1 __asm__("x1") = length;
    register uint64_t x2 __asm__("x2") = (uint32_t)prot;
    register uint64_t x8 __asm__("x8") = SYS_MPROTECT;
    __asm__ volatile("svc #0" : "+r"(x0)
        : "r"(x1), "r"(x2), "r"(x8) : "memory");
    return (NevaStatus)(int64_t)x0;
}

static inline int64_t sys_vmo_create_anonymous(uint64_t size_bytes,
                                                VmProt max_prot,
                                                uint32_t flags) {
    register uint64_t x0 __asm__("x0") = size_bytes;
    register uint64_t x1 __asm__("x1") = (uint32_t)max_prot;
    register uint64_t x2 __asm__("x2") = flags;
    register uint64_t x3 __asm__("x3") = 0;
    register uint64_t x8 __asm__("x8") = SYS_VMO_CREATE_ANONYMOUS;
    __asm__ volatile("svc #0" : "+r"(x0)
        : "r"(x1), "r"(x2), "r"(x3), "r"(x8) : "memory");
    return (int64_t)x0;
}

static inline int64_t sys_pager_create(uint32_t service_port,
                                       uint64_t cache_limit_pages,
                                       uint32_t flags) {
    register uint64_t x0 __asm__("x0") = service_port;
    register uint64_t x1 __asm__("x1") = cache_limit_pages;
    register uint64_t x2 __asm__("x2") = flags;
    register uint64_t x3 __asm__("x3") = 0;
    register uint64_t x8 __asm__("x8") = SYS_PAGER_CREATE;
    __asm__ volatile("svc #0" : "+r"(x0)
        : "r"(x1), "r"(x2), "r"(x3), "r"(x8) : "memory");
    return (int64_t)x0;
}

static inline int64_t sys_vmo_create_pager(
        uint32_t pager, const NevaPagerVmObjectCreateV1* request,
        size_t request_size) {
    register uint64_t x0 __asm__("x0") = pager;
    register uint64_t x1 __asm__("x1") = (uint64_t)(uintptr_t)request;
    register uint64_t x2 __asm__("x2") = request_size;
    register uint64_t x3 __asm__("x3") = 0;
    register uint64_t x8 __asm__("x8") = SYS_VMO_CREATE_PAGER;
    __asm__ volatile("svc #0" : "+r"(x0)
        : "r"(x1), "r"(x2), "r"(x3), "r"(x8) : "memory");
    return (int64_t)x0;
}

static inline NevaStatus sys_pager_fail(uint32_t pager, uint64_t fault_cookie,
                                        NevaStatus terminal_status) {
    register uint64_t x0 __asm__("x0") = pager;
    register uint64_t x1 __asm__("x1") = fault_cookie;
    register uint64_t x2 __asm__("x2") = (uint64_t)(int64_t)terminal_status;
    register uint64_t x3 __asm__("x3") = 0;
    register uint64_t x8 __asm__("x8") = SYS_PAGER_FAIL;
    __asm__ volatile("svc #0" : "+r"(x0)
        : "r"(x1), "r"(x2), "r"(x3), "r"(x8) : "memory");
    return (NevaStatus)(int64_t)x0;
}

static inline NevaStatus sys_pager_supply(uint32_t pager,
                                          uint64_t fault_cookie,
                                          uint32_t frame_grant,
                                          uint64_t valid_bytes) {
    register uint64_t x0 __asm__("x0") = pager;
    register uint64_t x1 __asm__("x1") = fault_cookie;
    register uint64_t x2 __asm__("x2") = frame_grant;
    register uint64_t x3 __asm__("x3") = valid_bytes;
    register uint64_t x8 __asm__("x8") = SYS_PAGER_SUPPLY;
    __asm__ volatile("svc #0" : "+r"(x0)
        : "r"(x1), "r"(x2), "r"(x3), "r"(x8) : "memory");
    return (NevaStatus)(int64_t)x0;
}

static inline NevaStatus sys_vmo_invalidate(
        uint32_t vmo, uint64_t offset, uint64_t length,
        uint64_t new_size, uint64_t expected_generation, uint32_t flags) {
    register uint64_t x0 __asm__("x0") = vmo;
    register uint64_t x1 __asm__("x1") = offset;
    register uint64_t x2 __asm__("x2") = length;
    register uint64_t x3 __asm__("x3") = new_size;
    register uint64_t x4 __asm__("x4") = expected_generation;
    register uint64_t x5 __asm__("x5") = flags;
    register uint64_t x8 __asm__("x8") = SYS_VMO_INVALIDATE;
    __asm__ volatile("svc #0" : "+r"(x0)
        : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x8)
        : "memory");
    return (NevaStatus)(int64_t)x0;
}

static inline NevaStatus sys_msync(void* address, uint64_t length,
                                   uint32_t flags, uint64_t deadline_ns) {
    register uint64_t x0 __asm__("x0") = (uint64_t)(uintptr_t)address;
    register uint64_t x1 __asm__("x1") = length;
    register uint64_t x2 __asm__("x2") = flags;
    register uint64_t x3 __asm__("x3") = deadline_ns;
    register uint64_t x8 __asm__("x8") = SYS_MSYNC;
    __asm__ volatile("svc #0" : "+r"(x0)
        : "r"(x1), "r"(x2), "r"(x3), "r"(x8) : "memory");
    return (NevaStatus)(int64_t)x0;
}

static inline NevaStatus sys_pager_mark_clean(
        uint32_t pager, uint64_t object_id, uint64_t page_index,
        uint64_t dirty_generation, uint64_t frame_id, NevaStatus status) {
    register uint64_t x0 __asm__("x0") = pager;
    register uint64_t x1 __asm__("x1") = object_id;
    register uint64_t x2 __asm__("x2") = page_index;
    register uint64_t x3 __asm__("x3") = dirty_generation;
    register uint64_t x4 __asm__("x4") = (uint64_t)(int64_t)status;
    register uint64_t x5 __asm__("x5") = frame_id;
    register uint64_t x8 __asm__("x8") = SYS_PAGER_MARK_CLEAN;
    __asm__ volatile("svc #0" : "+r"(x0)
        : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x8)
        : "memory");
    return (NevaStatus)(int64_t)x0;
}

// Shared Memory: Create a shared memory region of the given size.
// Returns a handle (or 0 on failure) that can be transferred via IPC.
static inline uint32_t sys_shm_create(size_t size) {
    register uint64_t x0 __asm__("x0") = (uint64_t)size;
    register uint64_t x8 __asm__("x8") = SYS_SHM_CREATE;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8) : "memory");
    return (uint32_t)x0;
}

// Shared Memory: Map a shared memory handle into the caller's address space.
// Returns the virtual address where the region was mapped (or -1 on failure).
static inline void* sys_shm_map(uint32_t handle) {
    register uint64_t x0 __asm__("x0") = (uint64_t)handle;
    register uint64_t x8 __asm__("x8") = SYS_SHM_MAP;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8) : "memory");
    return (void*)x0;
}

// Shared Memory: Unmap and release a shared memory mapping.
// Returns 0 on success, -1 on failure.
static inline int sys_shm_unmap(uint32_t handle) {
    register uint64_t x0 __asm__("x0") = (uint64_t)handle;
    register uint64_t x8 __asm__("x8") = SYS_SHM_UNMAP;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8) : "memory");
    return (int)x0;
}

// Create an IPC console proxy object. The calling process becomes the server.
// Returns a handle number, or -1 on failure.
static inline int64_t sys_create_ipc_console(void) {
    register uint64_t x0 __asm__("x0");
    register uint64_t x8 __asm__("x8") = SYS_CREATE_IPC_CONSOLE;
    __asm__ volatile("svc #0" : "=r"(x0) : "r"(x8) : "memory");
    return (int64_t)x0;
}

// Retired pathname/custom-console ABI; retained only for negative probes.
static inline uint64_t sys_spawn_with_console(const char* name,
                                               uint32_t console_handle,
                                               const char* argv_buf,
                                               size_t argv_len) {
    register uint64_t x0 __asm__("x0") = (uint64_t)name;
    register uint64_t x1 __asm__("x1") = (uint64_t)console_handle;
    register uint64_t x2 __asm__("x2") = (uint64_t)argv_buf;
    register uint64_t x3 __asm__("x3") = (uint64_t)argv_len;
    register uint64_t x8 __asm__("x8") = SYS_SPAWN_WITH_CONSOLE;
    __asm__ volatile("svc #0" : "+r"(x0)
        : "r"(x1), "r"(x2), "r"(x3), "r"(x8) : "memory");
    return x0;
}

// IPC: Send a message to an endpoint capability, optionally transferring a handle.
// Blocks until the target receives (RECV) and replies (REPLY).
// Returns the reply value.
static inline uint64_t sys_ipc_call(uint32_t endpoint, uint32_t method,
                                     uint64_t arg0, uint64_t arg1,
                                     uint32_t transfer_handle) {
    register uint64_t x0 __asm__("x0") = endpoint;
    register uint64_t x1 __asm__("x1") = method;
    register uint64_t x2 __asm__("x2") = arg0;
    register uint64_t x3 __asm__("x3") = arg1;
    register uint64_t x4 __asm__("x4") = transfer_handle;
    register uint64_t x5 __asm__("x5") = 0; // no buffer
    register uint64_t x8 __asm__("x8") = SYS_IPC_CALL;
    __asm__ volatile("svc #0" : "+r"(x0)
        : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x8) : "memory");
    return x0;
}

static inline uint64_t sys_ipc_call_handle(uint32_t endpoint, uint32_t method,
                                            uint64_t arg0, uint64_t arg1,
                                            uint32_t transfer_handle,
                                            uint32_t* reply_handle) {
    register uint64_t x0 __asm__("x0") = endpoint;
    register uint64_t x1 __asm__("x1") = method;
    register uint64_t x2 __asm__("x2") = arg0;
    register uint64_t x3 __asm__("x3") = arg1;
    register uint64_t x4 __asm__("x4") = transfer_handle;
    register uint64_t x5 __asm__("x5") = 0;
    register uint64_t x8 __asm__("x8") = SYS_IPC_CALL;
    __asm__ volatile("svc #0" : "+r"(x0), "+r"(x1)
        : "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x8) : "memory");
    if (reply_handle) *reply_handle = (uint32_t)x1;
    return x0;
}

// IPC: Send a message with a data buffer to an endpoint capability.
// buf points to user data of buf_len bytes (max 4088). Writable buffers are
// copied back on reply; read-only buffers are treated as input-only.
// x2 carries the buffer pointer, x5 carries the buffer length.
static inline uint64_t sys_ipc_call_buf(uint32_t endpoint, uint32_t method,
                                         const void* buf, uint32_t buf_len,
                                         uint64_t arg1,
                                         uint32_t transfer_handle) {
    register uint64_t x0 __asm__("x0") = endpoint;
    register uint64_t x1 __asm__("x1") = method;
    register uint64_t x2 __asm__("x2") = (uint64_t)buf;
    register uint64_t x3 __asm__("x3") = arg1;
    register uint64_t x4 __asm__("x4") = transfer_handle;
    register uint64_t x5 __asm__("x5") = buf_len;
    register uint64_t x8 __asm__("x8") = SYS_IPC_CALL;
    __asm__ volatile("svc #0" : "+r"(x0)
        : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x8) : "memory");
    return x0;
}

static inline uint64_t sys_ipc_call_buf_handle(
    uint32_t endpoint, uint32_t method, const void* buf, uint32_t buf_len,
    uint64_t arg1, uint32_t transfer_handle, uint32_t* reply_handle) {
    register uint64_t x0 __asm__("x0") = endpoint;
    register uint64_t x1 __asm__("x1") = method;
    register uint64_t x2 __asm__("x2") = (uint64_t)buf;
    register uint64_t x3 __asm__("x3") = arg1;
    register uint64_t x4 __asm__("x4") = transfer_handle;
    register uint64_t x5 __asm__("x5") = buf_len;
    register uint64_t x8 __asm__("x8") = SYS_IPC_CALL;
    __asm__ volatile("svc #0" : "+r"(x0), "+r"(x1)
        : "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x8) : "memory");
    if (reply_handle) *reply_handle = (uint32_t)x1;
    return x0;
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
// Fills in the IpcMessage and returns 0 on success.
static inline uint32_t sys_ipc_recv(IpcMessage* out) {
    register uint64_t x8 __asm__("x8") = SYS_IPC_RECV;
    register uint64_t x0 __asm__("x0");
    register uint64_t x1 __asm__("x1");
    register uint64_t x2 __asm__("x2");
    register uint64_t x3 __asm__("x3");
    register uint64_t x4 __asm__("x4");
    register uint64_t x5 __asm__("x5");
    __asm__ volatile("svc #0"
        : "=r"(x0), "=r"(x1), "=r"(x2), "=r"(x3), "=r"(x4), "=r"(x5)
        : "r"(x8) : "memory");
    if (out) {
        out->from_pid = (uint32_t)x0;
        out->method   = (uint32_t)x1;
        out->arg0     = x2;
        out->arg1     = x3;
        out->handle   = (uint32_t)x4;
        out->buf_len  = (uint32_t)x5;
    }
    return (uint32_t)x0;
}

// IPC: Reply to the last received message. Unblocks the sender.
// Optionally transfers a handle back to the caller (0 = none).
// If the callee wrote to USER_IPCBUF_BASE, the kernel copies data back
// to the caller's original buffer before freeing the page.
static inline int sys_ipc_reply(uint64_t retval, uint32_t handle) {
    register uint64_t x0 __asm__("x0") = retval;
    register uint64_t x1 __asm__("x1") = handle;
    register uint64_t x8 __asm__("x8") = SYS_IPC_REPLY;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x8) : "memory");
    return (int)x0;
}

// IPC: Non-blocking receive. Returns from_pid on success, (uint64_t)-1 if
// no message is pending. Same register layout as sys_ipc_recv.
static inline uint64_t sys_ipc_poll(IpcMessage* out) {
    register uint64_t x8 __asm__("x8") = SYS_IPC_POLL;
    register uint64_t x0 __asm__("x0");
    register uint64_t x1 __asm__("x1");
    register uint64_t x2 __asm__("x2");
    register uint64_t x3 __asm__("x3");
    register uint64_t x4 __asm__("x4");
    register uint64_t x5 __asm__("x5");
    __asm__ volatile("svc #0"
        : "=r"(x0), "=r"(x1), "=r"(x2), "=r"(x3), "=r"(x4), "=r"(x5)
        : "r"(x8) : "memory");
    if (out && x0 != (uint64_t)-1) {
        out->from_pid = (uint32_t)x0;
        out->method   = (uint32_t)x1;
        out->arg0     = x2;
        out->arg1     = x3;
        out->handle   = (uint32_t)x4;
        out->buf_len  = (uint32_t)x5;
    }
    return x0;
}

// Async IPC: Send a message without blocking. Returns slot_id (0-3) or -1.
static inline int64_t sys_ipc_async_call(uint32_t endpoint, uint32_t method,
                                          uint64_t arg0, uint64_t arg1,
                                          uint32_t transfer_handle) {
    register uint64_t x0 __asm__("x0") = endpoint;
    register uint64_t x1 __asm__("x1") = method;
    register uint64_t x2 __asm__("x2") = arg0;
    register uint64_t x3 __asm__("x3") = arg1;
    register uint64_t x4 __asm__("x4") = transfer_handle;
    register uint64_t x5 __asm__("x5") = 0; // no buffer
    register uint64_t x8 __asm__("x8") = SYS_IPC_ASYNC_CALL;
    __asm__ volatile("svc #0" : "+r"(x0)
        : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x8) : "memory");
    return (int64_t)x0;
}

// Async IPC with a copied input buffer. Returns slot_id (0-3) or -1.
static inline int64_t sys_ipc_async_call_buf(uint32_t endpoint, uint32_t method,
                                             const void* buf, uint32_t buf_len,
                                             uint64_t arg1,
                                             uint32_t transfer_handle) {
    register uint64_t x0 __asm__("x0") = endpoint;
    register uint64_t x1 __asm__("x1") = method;
    register uint64_t x2 __asm__("x2") = (uint64_t)buf;
    register uint64_t x3 __asm__("x3") = arg1;
    register uint64_t x4 __asm__("x4") = transfer_handle;
    register uint64_t x5 __asm__("x5") = buf_len;
    register uint64_t x8 __asm__("x8") = SYS_IPC_ASYNC_CALL;
    __asm__ volatile("svc #0" : "+r"(x0)
        : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x8) : "memory");
    return (int64_t)x0;
}

// Async IPC: Wait for an async reply. Pass -1 to wait for any slot.
// Returns retval for specific slot, or (slot_id << 32 | retval) for any.
static inline uint64_t sys_ipc_wait(int slot_id) {
    register uint64_t x0 __asm__("x0") = (uint64_t)slot_id;
    register uint64_t x8 __asm__("x8") = SYS_IPC_WAIT;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8) : "memory");
    return x0;
}

// Bootstrap init publishes the exact owner-bound `named` catalog slot.
static inline int sys_ns_register(const char* name, uint32_t handle, uint32_t rights) {
    register uint64_t x0 __asm__("x0") = (uint64_t)name;
    register uint64_t x1 __asm__("x1") = handle;
    register uint64_t x2 __asm__("x2") = rights;
    register uint64_t x8 __asm__("x8") = SYS_NS_REGISTER;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x8) : "memory");
    return (int)x0;
}

// Acquire the exact `named` bootstrap slot. Every other name fails.
static inline uint32_t sys_ns_lookup(const char* name) {
    register uint64_t x0 __asm__("x0") = (uint64_t)name;
    register uint64_t x8 __asm__("x8") = SYS_NS_LOOKUP;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x0), "r"(x8) : "memory");
    return (uint32_t)x0;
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

// Sleep for the specified duration in milliseconds.
static inline void sys_sleep(uint64_t ms) {
    register uint64_t x0 __asm__("x0") = ms;
    register uint64_t x8 __asm__("x8") = SYS_SLEEP;
    __asm__ volatile("svc #0" : : "r"(x0), "r"(x8) : "memory");
}

// ============================================================================
// String Functions (implemented in apps/libc/)
// ============================================================================

size_t strlen(const char* s);
int strcmp(const char* s1, const char* s2);
int strncmp(const char* s1, const char* s2, size_t n);
void* memcpy(void* dest, const void* src, size_t n);
void* memset(void* s, int c, size_t n);
int memcmp(const void* s1, const void* s2, size_t n);
void* memmove(void* dest, const void* src, size_t n);

// ============================================================================
// I/O Wrappers (implemented in apps/libc/)
// ============================================================================

void neva_print(const char* s);
void neva_println(const char* s);
void neva_putc(char c);
char neva_getc(void);
int neva_readline(char* buf, int max);
uint32_t neva_tty_handle(void);
NevaStatus neva_tty_set_foreground(uint32_t tty, uint32_t group);

// Extended console operations
void neva_set_cursor(uint32_t row, uint32_t col);
uint64_t neva_get_screen_size(void);
void neva_clear_screen(void);
void neva_clear_line(int mode);
void neva_put_at(char c, uint32_t row, uint32_t col);
void neva_show_cursor(int visible);

// ============================================================================
// String Tokenization (implemented in apps/libc/)
// ============================================================================

int str_split(char* input, char* tokens[], int max_tokens);

// ============================================================================
// Number Formatting (implemented in apps/libc/)
// ============================================================================

void int_to_str_buf(uint64_t val, char* buf, int bufsize);
void neva_print_int(uint64_t val);

// ============================================================================
// Signal Definitions and Wrappers
// ============================================================================

#define SIGHUP    1
#define SIGINT    2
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

typedef void (*sighandler_t)(int sig);
#define SIG_DFL  ((sighandler_t)0)
#define SIG_IGN  ((sighandler_t)1)
#define SIG_ERR  ((sighandler_t)-1)

static inline sighandler_t sys_sigaction(int sig, sighandler_t handler) {
    register uint64_t x0 __asm__("x0") = (uint64_t)sig;
    register uint64_t x1 __asm__("x1") = (uint64_t)handler;
    register uint64_t x8 __asm__("x8") = SYS_SIGACTION;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x8) : "memory");
    return (sighandler_t)x0;
}

static inline int sys_kill(uint32_t pid, int sig) {
    register uint64_t x0 __asm__("x0") = (uint64_t)pid;
    register uint64_t x1 __asm__("x1") = (uint64_t)sig;
    register uint64_t x8 __asm__("x8") = SYS_KILL;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x8) : "memory");
    return (int)x0;
}

// Revoke a capability handle from another process (0 = all other processes)
static inline int sys_revoke(uint32_t handle, uint32_t target_pid) {
    register uint64_t x0 __asm__("x0") = handle;
    register uint64_t x1 __asm__("x1") = target_pid;
    register uint64_t x8 __asm__("x8") = SYS_REVOKE;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x8) : "memory");
    return (int)x0;
}

// ============================================================================
// fork() / exec() Wrappers
// ============================================================================

typedef struct {
    int64_t child_pid;
    uint32_t child_process_handle;
} NevaForkResult;

static inline NevaForkResult sys_fork_capability(void) {
    register uint64_t x0 __asm__("x0") = 0;
    register uint64_t x1 __asm__("x1") = 0;
    register uint64_t x8 __asm__("x8") = SYS_FORK;
    __asm__ volatile("svc #0" : "+r"(x0), "+r"(x1)
        : "r"(x8) : "memory");
    return (NevaForkResult){
        .child_pid = (int64_t)x0,
        .child_process_handle = x0 > 0 && x1 <= UINT32_MAX ? (uint32_t)x1 : 0,
    };
}

static inline uint64_t sys_signal_mask(uint32_t operation, uint32_t mask) {
    register uint64_t x0 __asm__("x0") = operation;
    register uint64_t x1 __asm__("x1") = mask;
    register uint64_t x8 __asm__("x8") = SYS_SIGNAL_MASK;
    __asm__ volatile("svc #0" : "+r"(x0), "+r"(x1) : "r"(x8) : "memory");
    return x0;
}

static inline uint64_t sys_signal_epoch(void) {
    register uint64_t x0 __asm__("x0") = 3;
    register uint64_t x1 __asm__("x1") = 0;
    register uint64_t x8 __asm__("x8") = SYS_SIGNAL_MASK;
    __asm__ volatile("svc #0" : "+r"(x0), "+r"(x1) : "r"(x8) : "memory");
    return x1;
}

static inline NevaStatus sys_signal_suspend(uint32_t mask) {
    register uint64_t x0 __asm__("x0") = mask;
    register uint64_t x8 __asm__("x8") = SYS_SIGNAL_SUSPEND;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8) : "memory");
    return (NevaStatus)(int64_t)x0;
}

static inline sighandler_t sys_signal_action(int sig, sighandler_t handler,
                                             uint32_t mask, int update,
                                             uint32_t* old_mask) {
    register uint64_t x0 __asm__("x0") = (uint64_t)sig;
    register uint64_t x1 __asm__("x1") = (uintptr_t)handler;
    register uint64_t x2 __asm__("x2") = mask;
    register uint64_t x3 __asm__("x3") = (uint64_t)update;
    register uint64_t x8 __asm__("x8") = SYS_SIGNAL_ACTION;
    __asm__ volatile("svc #0" : "+r"(x0), "+r"(x1)
        : "r"(x2), "r"(x3), "r"(x8) : "memory");
    if (old_mask) *old_mask = (uint32_t)x1;
    return (sighandler_t)(uintptr_t)x0;
}

static inline NevaForkResult sys_fork_capability_flags(uint32_t flags) {
    register uint64_t x0 __asm__("x0") = flags;
    register uint64_t x1 __asm__("x1") = 0;
    register uint64_t x8 __asm__("x8") = SYS_FORK;
    __asm__ volatile("svc #0" : "+r"(x0), "+r"(x1)
        : "r"(x8) : "memory");
    return (NevaForkResult){
        .child_pid = (int64_t)x0,
        .child_process_handle = x0 > 0 && x1 <= UINT32_MAX ? (uint32_t)x1 : 0,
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
    register uint64_t x0 __asm__("x0") = executable;
    register uint64_t x1 __asm__("x1") = (uint64_t)argv_buf;
    register uint64_t x2 __asm__("x2") = (uint64_t)argv_len;
    register uint64_t x3 __asm__("x3") = 0;
    register uint64_t x8 __asm__("x8") = SYS_EXEC;
    __asm__ volatile(
        "svc #0" : "+r"(x0)
        : "r"(x1), "r"(x2), "r"(x3), "r"(x8) : "memory");
    return (int)x0;
}

// Vector form uses exactly argument_count non-empty, NUL-terminated strings
// in argv_buf. This preserves whitespace and quoting within each argument.
static inline int sys_exec_handle_vector(uint32_t executable,
                                         const char* argv_buf,
                                         size_t argv_len,
                                         uint16_t argument_count) {
    register uint64_t x0 __asm__("x0") = executable;
    register uint64_t x1 __asm__("x1") = (uint64_t)argv_buf;
    register uint64_t x2 __asm__("x2") = (uint64_t)argv_len;
    register uint64_t x3 __asm__("x3") = argument_count;
    register uint64_t x8 __asm__("x8") = SYS_EXEC;
    __asm__ volatile(
        "svc #0" : "+r"(x0)
        : "r"(x1), "r"(x2), "r"(x3), "r"(x8) : "memory");
    return (int)x0;
}

// Replace the current image and map one bounded, read-only personality-owned
// handoff record at USER_EXEC_INFO_BASE. The kernel treats the record as
// opaque and commits it atomically with argv and close-on-exec handles.
static inline int sys_exec_image(uint32_t executable, const char* argv_buf,
                                 size_t argv_len, uint16_t argument_count,
                                 const void* exec_info,
                                 size_t exec_info_length) {
    register uint64_t x0 __asm__("x0") = executable;
    register uint64_t x1 __asm__("x1") = (uint64_t)argv_buf;
    register uint64_t x2 __asm__("x2") = (uint64_t)argv_len;
    register uint64_t x3 __asm__("x3") = argument_count;
    register uint64_t x4 __asm__("x4") = (uint64_t)exec_info;
    register uint64_t x5 __asm__("x5") = exec_info_length;
    register uint64_t x8 __asm__("x8") = SYS_EXEC_IMAGE;
    __asm__ volatile(
        "svc #0" : "+r"(x0)
        : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x8)
        : "memory");
    return (int)x0;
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

// ============================================================================
// User Identity Wrappers
// ============================================================================

static inline uint16_t neva_getuid(void) {
    register uint64_t x8 __asm__("x8") = SYS_GETUID;
    __asm__ volatile("svc #0" : : "r"(x8) : "memory");
    register uint64_t x0 __asm__("x0");
    __asm__ volatile("" : "=r"(x0));
    return (uint16_t)x0;
}

static inline uint16_t neva_getgid(void) {
    register uint64_t x8 __asm__("x8") = SYS_GETGID;
    __asm__ volatile("svc #0" : : "r"(x8) : "memory");
    register uint64_t x0 __asm__("x0");
    __asm__ volatile("" : "=r"(x0));
    return (uint16_t)x0;
}

static inline int neva_setuid(uint16_t uid) {
    register uint64_t x0 __asm__("x0") = (uint64_t)uid;
    register uint64_t x8 __asm__("x8") = SYS_SETUID;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8) : "memory");
    return (int)x0;
}

static inline int neva_setgid(uint16_t gid) {
    register uint64_t x0 __asm__("x0") = (uint64_t)gid;
    register uint64_t x8 __asm__("x8") = SYS_SETGID;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8) : "memory");
    return (int)x0;
}

static inline uint16_t neva_geteuid(void) {
    register uint64_t x8 __asm__("x8") = SYS_GETEUID;
    __asm__ volatile("svc #0" : : "r"(x8) : "memory");
    register uint64_t x0 __asm__("x0");
    __asm__ volatile("" : "=r"(x0));
    return (uint16_t)x0;
}

static inline uint16_t neva_getegid(void) {
    register uint64_t x8 __asm__("x8") = SYS_GETEGID;
    __asm__ volatile("svc #0" : : "r"(x8) : "memory");
    register uint64_t x0 __asm__("x0");
    __asm__ volatile("" : "=r"(x0));
    return (uint16_t)x0;
}

static inline int neva_seteuid(uint16_t euid) {
    register uint64_t x0 __asm__("x0") = (uint64_t)euid;
    register uint64_t x8 __asm__("x8") = SYS_SETEUID;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8) : "memory");
    return (int)x0;
}

static inline int neva_setegid(uint16_t egid) {
    register uint64_t x0 __asm__("x0") = (uint64_t)egid;
    register uint64_t x8 __asm__("x8") = SYS_SETEGID;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8) : "memory");
    return (int)x0;
}

static inline int neva_getgroups(uint16_t* buf, int max) {
    register uint64_t x0 __asm__("x0") = (uint64_t)buf;
    register uint64_t x1 __asm__("x1") = (uint64_t)max;
    register uint64_t x8 __asm__("x8") = SYS_GETGROUPS;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x8) : "memory");
    return (int)x0;
}

static inline int neva_setgroups(const uint16_t* buf, int count) {
    register uint64_t x0 __asm__("x0") = (uint64_t)buf;
    register uint64_t x1 __asm__("x1") = (uint64_t)count;
    register uint64_t x8 __asm__("x8") = SYS_SETGROUPS;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x8) : "memory");
    return (int)x0;
}

// ============================================================================
// SHA-256 and Hex Helpers
// ============================================================================

typedef struct {
    uint32_t state[8];
    uint64_t count;
    uint8_t  buffer[64];
} Sha256Ctx;

void sha256_init(Sha256Ctx* ctx);
void sha256_update(Sha256Ctx* ctx, const uint8_t* data, size_t len);
void sha256_final(Sha256Ctx* ctx, uint8_t hash[32]);
void sha256(const uint8_t* data, size_t len, uint8_t hash[32]);

int neva_pbkdf2_sha256(const uint8_t* password, size_t password_len,
                       const uint8_t* salt, size_t salt_len,
                       uint32_t iterations, uint8_t output[32]);
int neva_constant_time_equal(const uint8_t* lhs, const uint8_t* rhs,
                             size_t size);
void neva_secure_clear(void* data, size_t size);

void bytes_to_hex(const uint8_t* data, size_t len, char* out);
int hex_to_bytes(const char* hex, uint8_t* out, size_t out_max);

// ============================================================================
// I/O Extensions
// ============================================================================

// Read line with masked echo (for password input). mask=0 for no echo.
int neva_readline_mask(char* buf, int max, char mask);

// Get random bytes from kernel PRNG
static inline uint64_t neva_random(void) {
    return sys_rpc(3, SYSTEM_RPC_RANDOM, 0, 0);
}

// ============================================================================
// TCP/IP Daemon IPC Protocol
// ============================================================================

// Socket types
#ifndef SOCK_STREAM
#define SOCK_STREAM     1
#endif
#ifndef SOCK_DGRAM
#define SOCK_DGRAM      2
#endif

// TCPIP daemon IPC methods
#define TCPIP_SOCKET      1
#define TCPIP_BIND        2
#define TCPIP_LISTEN      3
#define TCPIP_ACCEPT      4
#define TCPIP_CONNECT     5
#define TCPIP_SEND        6
#define TCPIP_RECV        7
#define TCPIP_CLOSE       8
#define TCPIP_SENDTO      9
#define TCPIP_RECVFROM    10
#define TCPIP_GETADDR     11
#define TCPIP_GETMAC      12
#define TCPIP_POLL        13
#define TCPIP_SHUTDOWN    14
#define TCPIP_GETSOCKNAME 15
#define TCPIP_GETPEERNAME 16
#define TCPIP_GETSTATE    17
#define TCPIP_DUP_EVENT   18
#define TCPIP_GETDNS      19
#define TCPIP_SETOPT      20
#define TCPIP_ADDREF      21

#define TCPIP_READY_READ  (1U << 0)
#define TCPIP_READY_WRITE (1U << 1)
#define TCPIP_READY_HUP   (1U << 2)
#define TCPIP_READY_ERR   (1U << 3)

#define TCPIP_OPT_REUSEADDR 1U
#define TCPIP_OPT_NODELAY   2U

#define TCPIP_TCP_CLOSED       0
#define TCPIP_TCP_LISTEN       1
#define TCPIP_TCP_SYN_SENT     2
#define TCPIP_TCP_SYN_RECEIVED 3
#define TCPIP_TCP_ESTABLISHED  4
#define TCPIP_TCP_FIN_WAIT_1   5
#define TCPIP_TCP_FIN_WAIT_2   6
#define TCPIP_TCP_CLOSING      7
#define TCPIP_TCP_TIME_WAIT    8
#define TCPIP_TCP_CLOSE_WAIT   9
#define TCPIP_TCP_LAST_ACK     10

typedef struct {
    uint32_t src_ip;
    uint16_t src_port;
    uint16_t data_len;
} NevaTcpipUdpHeaderV1;

_Static_assert(sizeof(NevaTcpipUdpHeaderV1) == 8, "NevaTcpipUdpHeaderV1 layout changed");

// Socket convenience wrappers (communicate with tcpipd via IPC)
// The endpoint capability must be resolved through the public named catalog.

static inline int tcpip_socket(uint32_t tcpip_endpoint, int type) {
    return (int)sys_ipc_call(tcpip_endpoint, TCPIP_SOCKET, (uint64_t)type, 0, 0);
}

static inline int tcpip_bind(uint32_t tcpip_endpoint, int sockfd, uint16_t port) {
    return (int)sys_ipc_call(tcpip_endpoint, TCPIP_BIND, (uint64_t)sockfd, (uint64_t)port, 0);
}

static inline int tcpip_listen(uint32_t tcpip_endpoint, int sockfd) {
    return (int)sys_ipc_call(tcpip_endpoint, TCPIP_LISTEN, (uint64_t)sockfd, 0, 0);
}

static inline int tcpip_accept(uint32_t tcpip_endpoint, int sockfd) {
    return (int)sys_ipc_call(tcpip_endpoint, TCPIP_ACCEPT, (uint64_t)sockfd, 0, 0);
}

static inline int tcpip_connect(uint32_t tcpip_endpoint, int sockfd,
                                 uint32_t ip, uint16_t port) {
    uint64_t packed = ((uint64_t)ip << 32) | (uint64_t)port;
    return (int)sys_ipc_call(tcpip_endpoint, TCPIP_CONNECT, (uint64_t)sockfd, packed, 0);
}

static inline int tcpip_send(uint32_t tcpip_endpoint, int sockfd,
                              const void* data, uint32_t len) {
    return (int)sys_ipc_call_buf(tcpip_endpoint, TCPIP_SEND, data, len,
                                  (uint64_t)sockfd, 0);
}

static inline int tcpip_recv(uint32_t tcpip_endpoint, int sockfd,
                              void* buf, uint32_t max_len) {
    return (int)sys_ipc_call_buf(tcpip_endpoint, TCPIP_RECV, buf, max_len,
                                  (uint64_t)sockfd, 0);
}

static inline int tcpip_close(uint32_t tcpip_endpoint, int sockfd) {
    return (int)sys_ipc_call(tcpip_endpoint, TCPIP_CLOSE, (uint64_t)sockfd, 0, 0);
}

static inline int tcpip_sendto(uint32_t tcpip_endpoint, int sockfd,
                                uint32_t ip, uint16_t port,
                                const void* data, uint32_t len) {
    // Pack sockfd, ip, port into arg1: upper 32 = ip, lower 16 = port, bits 16-31 = sockfd
    uint64_t packed = ((uint64_t)ip << 32) | ((uint64_t)(sockfd & 0xFFFF) << 16) | (uint64_t)port;
    return (int)sys_ipc_call_buf(tcpip_endpoint, TCPIP_SENDTO, data, len, packed, 0);
}

static inline uint32_t tcpip_getaddr(uint32_t tcpip_endpoint) {
    return (uint32_t)sys_ipc_call(tcpip_endpoint, TCPIP_GETADDR, 0, 0, 0);
}
