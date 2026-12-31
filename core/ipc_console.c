//
// ipc_console.c — IPC Console Proxy kernel object
//
// Forwards sys_rpc() calls to a userspace server process via IPC.
// Used by the terminal emulator to intercept the shell's console I/O.
//

#include "object.h"
#include "thread.h"
#include "handle.h"
#include "console.h"
#include "pmm.h"
#include "mmu.h"
#include "physical_access.h"
#include "user_access.h"
#include "ipc_buffer.h"
#include <stdint.h>
#include <stddef.h>

// Forward declarations for scheduler functions
extern NevaThread* scheduler_current_thread(void);
extern NevaThread* scheduler_find_by_pid(uint32_t pid);
extern NevaThread* scheduler_get_thread(int idx);
extern uint64_t scheduler_switch(uint64_t current_sp);
extern void* kmalloc(size_t size);
extern void kfree(void* ptr);

// ============================================================================
// IpcConsole type
// ============================================================================

typedef struct {
    NevaObject base;
    uint32_t server_pid;
    int32_t server_sched_index;
} IpcConsole;

static const char* ipc_console_get_type(NevaObject* obj) {
    (void)obj;
    return "ipc_console";
}

static void ipc_console_destroy(NevaObject* obj) {
    kfree(obj);
}

static uint64_t ipc_console_rpc(NevaObject* obj, const NevaMessage* msg) {
    // Should never be called — intercepted by trap.c before dispatch.
    (void)obj; (void)msg;
    return (uint64_t)-1;
}

static const INevaObjectVTable ipc_console_vtable = {
    .destroy  = ipc_console_destroy,
    .get_type = ipc_console_get_type,
    .rpc      = ipc_console_rpc,
};

// ============================================================================
// Public API
// ============================================================================

NevaObject* ipc_console_create(uint32_t server_pid) {
    IpcConsole* ic = (IpcConsole*)kmalloc(sizeof(IpcConsole));
    if (!ic) return NULL;
    object_init_typed(&ic->base, &ipc_console_vtable,
                      NEVA_OBJECT_IPC_CONSOLE);
    ic->server_pid = server_pid;
    ic->server_sched_index = -1;
    NevaThread* server = scheduler_find_by_pid(server_pid);
    if (server) {
        ic->server_sched_index = server->sched_index;
        scheduler_thread_release(server);
    }
    return &ic->base;
}

static NevaThread* ipc_console_resolve_server(uint32_t server_pid,
                                              int32_t sched_index) {
    if (sched_index >= 0 && sched_index < NEVA_MAX_THREADS) {
        NevaThread* server = scheduler_get_thread(sched_index);
        if (server) {
            if (server->id == server_pid && server->state < THREAD_DYING) {
                return server;
            }
            scheduler_thread_release(server);
        }
    }
    return scheduler_find_by_pid(server_pid);
}

// Forward an RPC call as IPC to the server process.
// Called from trap.c case 1 when an IpcConsole handle is detected.
// Uses `return scheduler_switch()` to block the caller — IPC_REPLY unblocks.
uint64_t ipc_console_forward(NevaObject* obj, void* frame_ptr, NevaThread* caller) {
    IpcConsole* ic = (IpcConsole*)obj;
    TrapFrame* frame = (TrapFrame*)frame_ptr;
    uint32_t server_pid = ic->server_pid;
    int32_t server_sched_index = ic->server_sched_index;
    // The trap dispatcher transfers its pinned reference here. Nothing below
    // needs the proxy after copying its immutable server identity, so release
    // it before any path can context-switch indefinitely.
    object_release(obj);

    // 1. Find the server thread (O(1) cached slot lookup with O(T) fallback).
    NevaThread* server = ipc_console_resolve_server(server_pid,
                                                    server_sched_index);
    if (!server || server->state >= THREAD_DYING) {
        if (server) scheduler_thread_release(server);
        frame->x[0] = (uint64_t)-1;
        return (uint64_t)frame;
    }

    // 2. Marshal PRINT directly into the IPC page (single copy, no stack buffer).
    uintptr_t print_page = 0;
    uint32_t print_length = 0;
    if ((uint32_t)frame->x[1] == CONSOLE_RPC_PRINT) {
        print_page = ipc_buffer_allocate();
        if (!print_page) {
            scheduler_thread_release(server);
            frame->x[0] = (uint64_t)-1;
            return (uint64_t)frame;
        }
        char* destination = (char*)physical_to_kernel(print_page);
        int length = copy_string_from_user(caller->address_space, destination,
                                           CONSOLE_RPC_TEXT_MAX,
                                           (uintptr_t)frame->x[2]);
        if (length < 0) {
            ipc_buffer_release(print_page);
            scheduler_thread_release(server);
            frame->x[0] = (uint64_t)-1;
            return (uint64_t)frame;
        }
        print_length = (uint32_t)length;
        if (print_length == 0U) {
            ipc_buffer_release(print_page);
            print_page = 0;
        }
    }

    uint64_t ipc_irq_state = ipc_rendezvous_lock();
    if (server->state >= THREAD_DYING) {
        ipc_rendezvous_unlock(ipc_irq_state);
        ipc_buffer_release(print_page);
        scheduler_thread_release(server);
        frame->x[0] = (uint64_t)-1;
        return (uint64_t)frame;
    }

    // 3. Populate caller's IPC state from the trap frame
    //    frame layout for RPC: x[1]=method, x[2]=arg0, x[3]=arg1, x[4]=arg2
    caller->ipc_msg.method = (uint32_t)frame->x[1];
    caller->ipc_msg.arg0   = frame->x[2];
    caller->ipc_msg.arg1   = frame->x[3];
    caller->ipc_msg.arg2   = 0;
    caller->ipc_msg.caller = NULL;
    caller->ipc_peer       = server_pid;
    caller->ipc_transfer_handle = 0;

    caller->ipc_buf_paddr = print_page;
    caller->ipc_buf_len = print_length;
    caller->ipc_buf_caller_va = 0;
    if (caller->ipc_msg.method == CONSOLE_RPC_PRINT) {
        caller->ipc_msg.arg0 = print_page ? USER_IPCBUF_BASE : 0;
        caller->ipc_msg.arg2 = print_length;
    }

    // 4. Block the caller
    caller->ipc_state = IPC_CALLING;
    caller->kernel_sp = (uint64_t)frame;
    __atomic_store_n(&caller->ipc_reply_staged, 0U, __ATOMIC_RELEASE);
    scheduler_block_thread(caller, BLOCK_REASON_IPC_CALL);

    // 5. Try to deliver immediately if server is waiting for IPC
    int delivered = 0;
    if ((server->state == THREAD_BLOCKED || server->state == THREAD_STOPPED)
        && server->wait.reason == BLOCK_REASON_IPC_RECEIVE
        && server->ipc_state == IPC_RECEIVING) {
        uintptr_t window_va = USER_IPCBUF_BASE;
        int mapped_window = 0;
        // Map buffer page FIRST before mutating server state.
        if (caller->ipc_buf_paddr && server->address_space) {
            if (ipc_window_map_at(server, caller->ipc_buf_paddr,
                                  caller->ipc_buf_len, &window_va) < 0) {
                caller->ipc_state = IPC_NONE;
                caller->ipc_peer = 0;
                scheduler_cancel_current_block(caller);
                ipc_buffer_cleanup_thread(caller);
                ipc_rendezvous_unlock(ipc_irq_state);
                scheduler_thread_release(server);
                frame->x[0] = (uint64_t)-1;
                return (uint64_t)frame;
            }
            mapped_window = 1;
        }

        uint64_t arg0_val = (mapped_window
                             && caller->ipc_msg.method == CONSOLE_RPC_PRINT)
            ? window_va : caller->ipc_msg.arg0;
        uint64_t regs[6] = {
            caller->id,
            caller->ipc_msg.method,
            arg0_val,
            caller->ipc_msg.arg1,
            0,
            caller->ipc_buf_len,
        };
        if (scheduler_unblock_ipc_regs(server, BLOCK_REASON_IPC_RECEIVE,
                                       regs, 6U)) {
            if (!mapped_window) ipc_window_unmap(server);
            caller->ipc_msg.arg0 = arg0_val;
            caller->ipc_msg.caller = server;  // Mark delivered (prevent replay).
            server->ipc_peer = caller->id;
            server->ipc_recv_async = 0;
            server->ipc_state = IPC_NONE;
            delivered = 1;
        } else if (mapped_window) {
            ipc_window_unmap(server);
        }
    }
    if (!delivered) {
        // Server is not waiting yet (or lost wakeup race); register on O(1)
        // pending-sender list so next IPC_RECV picks up this call.
        ipc_pending_enqueue_sync(server, caller);
    }

    // 6. Context switch — blocks until IPC_REPLY wakes the caller
    ipc_rendezvous_unlock(ipc_irq_state);
    scheduler_thread_release(server);
    if (scheduler_commit_current_block(caller)) {
        return scheduler_switch((uint64_t)frame);
    }
    return (uint64_t)frame;
}
