#include "cap_internal.h"
#include "block.h"
#include "console.h"
#include "device_abi.h"
#include "fb.h"
#include "input.h"
#include "job_control.h"
#include "net.h"
#include "pager.h"
#include "service.h"
#include "shm.h"
#include "system.h"
#include "usb_abi.h"
#include "vfs.h"

static uint32_t console_method_rights(uint32_t method) {
    switch (method) {
    case CONSOLE_RPC_GETC:
    case CONSOLE_RPC_GET_CURSOR:
    case CONSOLE_RPC_GET_SIZE:
    case CONSOLE_RPC_DUP_READ_EVENT:
    case CONSOLE_RPC_READ_OUTPUT:
    case CONSOLE_RPC_DUP_OUTPUT_EVENT:
        return HANDLE_RIGHT_READ;
    case CONSOLE_RPC_REGISTER_READ_EVENT:
    case CONSOLE_RPC_SET_UART_MUTE:
        return HANDLE_RIGHT_ADMIN;
    case CONSOLE_RPC_PUTC:
    case CONSOLE_RPC_PRINT:
    case CONSOLE_RPC_SET_CURSOR:
    case CONSOLE_RPC_CLEAR:
    case CONSOLE_RPC_CLEAR_LINE:
    case CONSOLE_RPC_PUT_AT:
    case CONSOLE_RPC_SHOW_CURSOR:
        return HANDLE_RIGHT_WRITE;
    default:
        return 0;
    }
}

static uint32_t process_method_rights(uint32_t method) {
    switch (method) {
    case PROCESS_RPC_QUERY:
    case PROCESS_RPC_QUERY_JOB_CONTROL:
    case PROCESS_RPC_DUP_EXIT_EVENT:
    case PROCESS_RPC_DUP_STATE_EVENT:
    case PROCESS_RPC_GETSID:
    case PROCESS_RPC_GETPGID:
        return HANDLE_RIGHT_INSPECT;
    case PROCESS_RPC_SIGNAL:
    case PROCESS_RPC_TERMINATE:
        return HANDLE_RIGHT_SIGNAL;
    case PROCESS_RPC_RESUME:
    case PROCESS_RPC_SETSID:
    case PROCESS_RPC_SETPGID:
    case PROCESS_RPC_DUP_GROUP:
        return HANDLE_RIGHT_ADMIN;
    default:
        return 0;
    }
}

static uint32_t process_group_method_rights(uint32_t method) {
    if (method == PROCESS_GROUP_RPC_QUERY
        || method == PROCESS_GROUP_RPC_DUP_STATE_EVENT
        || method == PROCESS_GROUP_RPC_DUP_MEMBER_PROCESS) {
        return HANDLE_RIGHT_INSPECT;
    }
    return method == PROCESS_GROUP_RPC_SIGNAL
            || method == PROCESS_GROUP_RPC_VALIDATE_SIGNAL_AUTHORITY
            || method == PROCESS_GROUP_RPC_CONTAINS_PROCESS
            || method == PROCESS_GROUP_RPC_SIGNAL_IF_MEMBER
            || method == PROCESS_GROUP_RPC_SIGNAL_IF_MEMBER_UNMASKED
            || method == PROCESS_GROUP_RPC_DUP_SESSION_LEADER
        ? HANDLE_RIGHT_SIGNAL : 0;
}

static uint32_t boot_bundle_method_rights(uint32_t method) {
    switch (method) {
    case BOOT_BUNDLE_RPC_OPEN_EXECUTABLE:
        return HANDLE_RIGHT_EXECUTE;
    case BOOT_BUNDLE_RPC_OPEN_MANIFEST:
    case BOOT_BUNDLE_RPC_OPEN_DATA:
        return HANDLE_RIGHT_READ;
    case BOOT_BUNDLE_RPC_LIST:
        return HANDLE_RIGHT_ENUMERATE;
    case BOOT_BUNDLE_RPC_VERIFY:
        return HANDLE_RIGHT_INSPECT;
    default:
        return 0;
    }
}

static uint32_t device_family_method_rights(NevaObjectType type,
                                            uint32_t method) {
    switch (type) {
    case NEVA_OBJECT_DEVICE_CATALOG:
        if (method == DEVICE_CATALOG_RPC_QUERY) return HANDLE_RIGHT_INSPECT;
        if (method == DEVICE_CATALOG_RPC_LIST) return HANDLE_RIGHT_ENUMERATE;
        return HANDLE_RIGHT_ADMIN;
    case NEVA_OBJECT_DEVICE:
        return method == DEVICE_RPC_QUERY ? HANDLE_RIGHT_INSPECT
                                           : HANDLE_RIGHT_ADMIN;
    case NEVA_OBJECT_USB_HOST:
        if (method == USB_HOST_RPC_QUERY) return HANDLE_RIGHT_INSPECT;
        if (method == USB_HOST_RPC_SUBMIT) return HANDLE_RIGHT_WRITE;
        return HANDLE_RIGHT_ADMIN;
    case NEVA_OBJECT_IRQ:
        return method == IRQ_RPC_QUERY ? HANDLE_RIGHT_INSPECT
                                       : HANDLE_RIGHT_WRITE;
    case NEVA_OBJECT_MMIO_REGION:
        if (method == MMIO_RPC_QUERY) return HANDLE_RIGHT_INSPECT;
        return HANDLE_RIGHT_WRITE;
    case NEVA_OBJECT_DMA_DOMAIN:
        return method == DMA_DOMAIN_RPC_QUERY ? HANDLE_RIGHT_INSPECT
                                              : HANDLE_RIGHT_ADMIN;
    case NEVA_OBJECT_DMA_BUFFER:
        if (method == DMA_BUFFER_RPC_QUERY) return HANDLE_RIGHT_INSPECT;
        if (method == DMA_BUFFER_RPC_SYNC_FOR_CPU) return HANDLE_RIGHT_READ;
        return HANDLE_RIGHT_WRITE;
    default:
        return 0;
    }
}

uint32_t cap_rpc_method_rights(NevaObjectType type, uint32_t method) {
    switch (type) {
    case NEVA_OBJECT_BYTE_STREAM_READER:
        return HANDLE_RIGHT_READ;
    case NEVA_OBJECT_BYTE_STREAM_WRITER:
        return HANDLE_RIGHT_WRITE;
    case NEVA_OBJECT_CONSOLE:
    case NEVA_OBJECT_IPC_CONSOLE:
        return console_method_rights(method);
    case NEVA_OBJECT_VFS:
        return (method == VFS_RPC_OPEN || method == VFS_RPC_OPEN_EXEC
                || method == VFS_RPC_LIST)
            ? HANDLE_RIGHT_READ : HANDLE_RIGHT_WRITE;
    case NEVA_OBJECT_FILE:
        return (method == FILE_RPC_WRITE || method == FILE_RPC_CHMOD
                || method == FILE_RPC_CHOWN)
            ? HANDLE_RIGHT_WRITE
            : (method == FILE_RPC_CLOSE ? 0 : HANDLE_RIGHT_READ);
    case NEVA_OBJECT_BLOCK:
        return method == BLOCK_RPC_WRITE ? HANDLE_RIGHT_WRITE : HANDLE_RIGHT_READ;
    case NEVA_OBJECT_NET:
        return method == NET_RPC_SEND ? HANDLE_RIGHT_WRITE : HANDLE_RIGHT_READ;
    case NEVA_OBJECT_INPUT:
        return HANDLE_RIGHT_READ;
    case NEVA_OBJECT_SYSTEM:
        // SYSTEM_RPC_SET_COMM only names msg->caller->comm; bootstrap.system
        // is distributed with READ|RPC[|ADMIN|TRANSFER] and never WRITE.
        return (method == SYSTEM_RPC_POWEROFF || method == SYSTEM_RPC_REBOOT)
            ? HANDLE_RIGHT_ADMIN : HANDLE_RIGHT_READ;
    case NEVA_OBJECT_FRAMEBUFFER:
        return method == FB_RPC_FLUSH ? HANDLE_RIGHT_WRITE : HANDLE_RIGHT_READ;
    case NEVA_OBJECT_PROCESS_FACTORY:
        return HANDLE_RIGHT_ADMIN;
    case NEVA_OBJECT_PROCESS:
        return process_method_rights(method);
    case NEVA_OBJECT_JOB_CONTROL:
        return method == JOB_CONTROL_RPC_QUERY
                || method == JOB_CONTROL_RPC_ENUMERATE
            ? HANDLE_RIGHT_INSPECT : HANDLE_RIGHT_ADMIN;
    case NEVA_OBJECT_PROCESS_GROUP:
        return process_group_method_rights(method);
    case NEVA_OBJECT_SERVICE_DOMAIN:
        return method == SERVICE_DOMAIN_RPC_QUERY
                   || method == SERVICE_DOMAIN_RPC_DUP_EMPTY_EVENT
            ? HANDLE_RIGHT_INSPECT : HANDLE_RIGHT_SIGNAL;
    case NEVA_OBJECT_SERVICE_PORT:
        return method == SERVICE_PORT_RPC_QUERY ? HANDLE_RIGHT_INSPECT
                                                : HANDLE_RIGHT_ADMIN;
    case NEVA_OBJECT_REMOTE_OBJECT:
    case NEVA_OBJECT_NAMESPACE_VIEW:
    case NEVA_OBJECT_DIRECTORY:
    case NEVA_OBJECT_REMOTE_FILE:
    case NEVA_OBJECT_FILE_DESCRIPTION:
    case NEVA_OBJECT_MOUNT_PROVIDER:
    case NEVA_OBJECT_PAGER_FILE:
    case NEVA_OBJECT_TTY_CONTROLLER:
    case NEVA_OBJECT_PTY_MASTER:
    case NEVA_OBJECT_PTY_SLAVE:
        return method == REMOTE_OBJECT_RPC_SET_OPEN_FLAGS
            ? HANDLE_RIGHT_WRITE : HANDLE_RIGHT_INSPECT;
    case NEVA_OBJECT_VM_OBJECT:
        if (method == VM_OBJECT_RPC_QUERY) return HANDLE_RIGHT_INSPECT;
        if (method == VM_OBJECT_RPC_RESIZE || method == VM_OBJECT_RPC_SEAL
            || method == VM_OBJECT_RPC_REVOKE) {
            return HANDLE_RIGHT_WRITE;
        }
        if (method == VM_OBJECT_RPC_PREFILL) return HANDLE_RIGHT_ADMIN;
        return 0;
    case NEVA_OBJECT_PAGER:
        return method == PAGER_RPC_QUERY || method == PAGER_RPC_QUERY_STATS
            ? HANDLE_RIGHT_INSPECT : 0;
    case NEVA_OBJECT_FRAME_GRANT:
        if (method == FRAME_GRANT_RPC_QUERY) return HANDLE_RIGHT_INSPECT;
        if (method == FRAME_GRANT_RPC_MAP) return HANDLE_RIGHT_WRITE;
        return method == FRAME_GRANT_RPC_UNMAP ? HANDLE_RIGHT_ADMIN : 0;
    case NEVA_OBJECT_SERVICE_BINDING:
        return method == SERVICE_BINDING_RPC_QUERY ? HANDLE_RIGHT_INSPECT
                                                   : HANDLE_RIGHT_ADMIN;
    case NEVA_OBJECT_BOOT_BUNDLE:
        return boot_bundle_method_rights(method);
    case NEVA_OBJECT_DEVICE_CATALOG:
    case NEVA_OBJECT_DEVICE:
    case NEVA_OBJECT_USB_HOST:
    case NEVA_OBJECT_IRQ:
    case NEVA_OBJECT_MMIO_REGION:
    case NEVA_OBJECT_DMA_DOMAIN:
    case NEVA_OBJECT_DMA_BUFFER:
        return device_family_method_rights(type, method);
    case NEVA_OBJECT_SHM:
        return method == SHM_RPC_QUERY ? HANDLE_RIGHT_READ : 0;
    case NEVA_OBJECT_UNKNOWN:
    case NEVA_OBJECT_DRIVER:
    case NEVA_OBJECT_IPC_ENDPOINT:
    case NEVA_OBJECT_CREDENTIAL:
    case NEVA_OBJECT_CREDENTIAL_AUTHORITY:
    default:
        return 0;
    }
}
