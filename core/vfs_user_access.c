//
// Userspace memory marshalling for VFS object RPCs.
//

#include "vfs_user_access.h"
#include "handle.h"
#include "user_access.h"
#include "vfs.h"
#include <stddef.h>
#include <stdint.h>

extern void* kmalloc(size_t size);
extern void kfree(void* ptr);

static int copy_path_argument(const NevaMessage* msg, char* destination,
                              uintptr_t source) {
    return copy_string_from_rpc(msg, destination, VFS_RPC_PATH_MAX, source) < 0
        ? -1 : 0;
}

static uint64_t promote_open_handle(const NevaMessage* msg, uint64_t result,
                                    int executable) {
    if (result == NEVA_INVALID_HANDLE || result == (uint64_t)-1) return result;
    if (result > UINT32_MAX) return (uint64_t)-1;

    neva_handle_t global_handle = (neva_handle_t)result;
    NevaObject* object = handle_acquire(global_handle);
    if (!object) return (uint64_t)-1;

    uint32_t rights = HANDLE_RIGHT_ALL;
    if (executable) rights |= HANDLE_RIGHT_EXECUTE | HANDLE_RIGHT_EXECUTE_MAP;
    neva_handle_t process_handle = process_handle_register(msg->caller, object,
                                                            rights);
    handle_release(global_handle);
    object_release(object);
    return process_handle != NEVA_INVALID_HANDLE
        ? (uint64_t)process_handle : (uint64_t)-1;
}

static uint64_t dispatch_list(NevaObject* self, const NevaMessage* msg,
                              VfsTrustedRpc trusted_rpc) {
    size_t output_size = (msg->arg1 > VFS_RPC_LIST_MAX)
        ? VFS_RPC_LIST_MAX : (size_t)msg->arg1;
    if (!rpc_range_accessible(msg, (uintptr_t)msg->arg0, output_size, 1)) {
        return (uint64_t)-1;
    }

    char path[VFS_RPC_PATH_MAX];
    NevaMessage safe = *msg;
    safe.caller = NULL;
    if (msg->arg2) {
        if (copy_path_argument(msg, path, (uintptr_t)msg->arg2) < 0) {
            return (uint64_t)-1;
        }
        safe.arg2 = (uint64_t)(uintptr_t)path;
    }

    char* output = NULL;
    if (output_size > 0) {
        output = (char*)kmalloc(output_size);
        if (!output) return (uint64_t)-1;
    }
    safe.arg0 = (uint64_t)(uintptr_t)output;
    safe.arg1 = output_size;

    uint64_t result = trusted_rpc(self, &safe);
    if (result == (uint64_t)-1 || result > output_size) {
        if (output) kfree(output);
        return (uint64_t)-1;
    }

    size_t copy_size = (size_t)result;
    if (copy_size < output_size) copy_size++;
    if (copy_to_rpc(msg, (uintptr_t)msg->arg0, output, copy_size) < 0) {
        if (output) kfree(output);
        return (uint64_t)-1;
    }
    if (output) kfree(output);
    return result;
}

uint64_t vfs_dispatch_with_user_copy(NevaObject* self, const NevaMessage* msg,
                                     VfsTrustedRpc trusted_rpc) {
    if (!self || !msg || !trusted_rpc) return (uint64_t)-1;
    if (!msg->caller) return trusted_rpc(self, msg);

    if (msg->method == VFS_RPC_LIST) {
        return dispatch_list(self, msg, trusted_rpc);
    }

    int has_path = msg->method == VFS_RPC_OPEN
        || msg->method == VFS_RPC_OPEN_EXEC
        || msg->method == VFS_RPC_CREATE
        || msg->method == VFS_RPC_UNLINK
        || msg->method == VFS_RPC_MKDIR
        || msg->method == VFS_RPC_RMDIR
        || msg->method == VFS_RPC_RENAME
        || msg->method == VFS_RPC_LINK;
    if (!has_path) return trusted_rpc(self, msg);

    char path[VFS_RPC_PATH_MAX];
    if (copy_path_argument(msg, path, (uintptr_t)msg->arg0) < 0) {
        return (uint64_t)-1;
    }

    NevaMessage safe = *msg;
    safe.arg0 = (uint64_t)(uintptr_t)path;
    safe.caller = NULL;

    char second_path[VFS_RPC_PATH_MAX];
    if (msg->method == VFS_RPC_RENAME || msg->method == VFS_RPC_LINK) {
        if (copy_path_argument(msg, second_path, (uintptr_t)msg->arg1) < 0) {
            return (uint64_t)-1;
        }
        safe.arg1 = (uint64_t)(uintptr_t)second_path;
    }

    uint64_t result = trusted_rpc(self, &safe);
    if (msg->method == VFS_RPC_OPEN || msg->method == VFS_RPC_OPEN_EXEC
        || msg->method == VFS_RPC_CREATE) {
        return promote_open_handle(msg, result,
                                   msg->method == VFS_RPC_OPEN_EXEC);
    }
    return result;
}
