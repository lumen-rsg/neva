#include "trap_internal.h"
#include "fb.h"
#include "handle.h"
#include "vfs.h"

extern NevaObject* ipc_console_create(uint32_t server_pid);
extern uint64_t ipc_console_forward(NevaObject* obj, void* frame, NevaThread* caller);

TrapSyscallResult trap_sys_rpc(TrapFrame* frame) {
    NevaThread* current = scheduler_current_thread();
    if (frame->x[0] > UINT32_MAX || frame->x[1] > UINT32_MAX) {
        frame->x[0] = (uint64_t)-1;
        return trap_syscall_continue();
    }
    uint32_t capability_rights = 0;
    NevaObject* obj = process_handle_acquire_rpc(
        current, (neva_handle_t)frame->x[0],
        (uint32_t)frame->x[1], &capability_rights);
    if (obj && obj->vtable->rpc) {
        // Intercept IpcConsole — forward RPC as IPC to server
        if (obj->type == NEVA_OBJECT_IPC_CONSOLE) {
            // ipc_console_forward consumes this pinned reference
            // before it can context-switch the caller.
            return trap_syscall_switch(ipc_console_forward(obj, frame, current));
        }
        NevaMessage msg = {
            .method = (uint32_t)frame->x[1],
            .arg0 = frame->x[2],
            .arg1 = frame->x[3],
            .arg2 = frame->x[4],
            .caller = current,
        };
        uint64_t result = obj->vtable->rpc(obj, &msg);
        int returns_handle = (obj->type == NEVA_OBJECT_VFS
                              && (msg.method == VFS_RPC_OPEN
                                  || msg.method == VFS_RPC_OPEN_EXEC
                                  || msg.method == VFS_RPC_CREATE))
            || (obj->type == NEVA_OBJECT_FRAMEBUFFER
                && msg.method == FB_RPC_MAP);
        if (returns_handle && result != NEVA_INVALID_HANDLE
            && result != (uint64_t)-1) {
            uint32_t result_ceiling = capability_rights;
            if (obj->type == NEVA_OBJECT_VFS
                && msg.method == VFS_RPC_OPEN_EXEC) {
                result_ceiling |= HANDLE_RIGHT_EXECUTE
                    | HANDLE_RIGHT_EXECUTE_MAP;
            }
            if (result > UINT32_MAX
                || process_handle_attenuate(
                       current, (neva_handle_t)result,
                       result_ceiling) < 0) {
                if (result <= UINT32_MAX) {
                    process_handle_release(
                        current, (neva_handle_t)result);
                }
                result = (uint64_t)-1;
            }
        }
        frame->x[0] = result;
        object_release(obj);
    } else {
        if (obj) object_release(obj);
        frame->x[0] = (uint64_t)-1;
    }
    return trap_syscall_continue();
}

void trap_sys_create_ipc_console(TrapFrame* frame) {
    NevaThread* current = scheduler_current_thread();
    NevaObject* ipc_obj = ipc_console_create(current->id);
    if (!ipc_obj) {
        frame->x[0] = (uint64_t)-1;
        return;
    }
    neva_handle_t h = process_handle_register(current, ipc_obj, HANDLE_RIGHT_ALL);
    if (h == NEVA_INVALID_HANDLE && ipc_obj->vtable->destroy) {
        ipc_obj->vtable->destroy(ipc_obj);
    }
    frame->x[0] = (uint64_t)h;
}
