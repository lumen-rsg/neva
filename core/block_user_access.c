//
// Userspace memory marshalling for block-device RPCs.
//

#include "block_user_access.h"
#include "block.h"
#include "user_access.h"
#include <stddef.h>
#include <stdint.h>

extern void* kmalloc(size_t size);
extern void kfree(void* ptr);

uint64_t block_dispatch_with_user_copy(NevaObject* self, const NevaMessage* msg,
                                       BlockTrustedRpc trusted_rpc) {
    if (!self || !msg || !trusted_rpc) return (uint64_t)-1;
    if (!msg->caller) return trusted_rpc(self, msg);
    if (msg->method != BLOCK_RPC_READ && msg->method != BLOCK_RPC_WRITE) {
        return trusted_rpc(self, msg);
    }

    if (msg->arg0 > UINT32_MAX || msg->arg2 > BLOCK_RPC_MAX_SECTORS) {
        return (uint64_t)-1;
    }

    size_t byte_count = (size_t)msg->arg2 * BLOCK_SIZE;
    uintptr_t user_buffer = (uintptr_t)msg->arg1;
    int write_access = msg->method == BLOCK_RPC_READ;
    if (!rpc_range_accessible(msg, user_buffer, byte_count, write_access)) {
        return (uint64_t)-1;
    }

    uint8_t* bounce = NULL;
    if (byte_count > 0) {
        bounce = (uint8_t*)kmalloc(byte_count);
        if (!bounce) return (uint64_t)-1;
    }

    if (msg->method == BLOCK_RPC_WRITE
        && copy_from_rpc(msg, bounce, user_buffer, byte_count) < 0) {
        if (bounce) kfree(bounce);
        return (uint64_t)-1;
    }

    NevaMessage safe = *msg;
    safe.arg1 = (uint64_t)(uintptr_t)bounce;
    safe.caller = NULL;
    uint64_t result = trusted_rpc(self, &safe);
    if (result == (uint64_t)-1 || result > msg->arg2) {
        if (bounce) kfree(bounce);
        return (uint64_t)-1;
    }

    if (msg->method == BLOCK_RPC_READ) {
        size_t result_bytes = (size_t)result * BLOCK_SIZE;
        if (copy_to_rpc(msg, user_buffer, bounce, result_bytes) < 0) {
            if (bounce) kfree(bounce);
            return (uint64_t)-1;
        }
    }

    if (bounce) kfree(bounce);
    return result;
}
