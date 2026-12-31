#include "../trap_internal.h"
#include "handle.h"
#include "ipc_buffer.h"
#include "physical_access.h"
#include "user_access.h"

void trap_sys_ipc_reply(TrapFrame* frame) {
    NevaThread* replier = scheduler_current_thread();
    if (!replier || frame->x[1] > UINT32_MAX) {
        frame->x[0] = (uint64_t)-1;
        return;
    }
    uint64_t retval = frame->x[0];
    neva_handle_t reply_handle = (neva_handle_t)frame->x[1];
    uint64_t ipc_irq_state = ipc_rendezvous_lock();

    if (replier->ipc_peer == 0) {
        frame->x[0] = (uint64_t)-1;
        ipc_rendezvous_unlock(ipc_irq_state);
        return;
    }

    // Find the caller we're replying to
    NevaThread* caller = scheduler_find_by_pid(replier->ipc_peer);
    if (!caller) {
        ipc_window_unmap(replier);
        replier->ipc_peer = 0;
        replier->ipc_state = IPC_NONE;
        replier->ipc_recv_async = 0;
        frame->x[0] = (uint64_t)-1;
        ipc_rendezvous_unlock(ipc_irq_state);
        return;
    }

    // Use the flag set during IPC_RECV to determine reply type
    int was_sync = !replier->ipc_recv_async;
    neva_handle_t rollback_handle = NEVA_INVALID_HANDLE;

    if (was_sync) {
        if ((caller->state != THREAD_BLOCKED && caller->state != THREAD_STOPPED)
            || caller->wait.reason != BLOCK_REASON_IPC_CALL
            || caller->ipc_state != IPC_CALLING
            || caller->ipc_peer != replier->id) {
            ipc_window_unmap(replier);
            replier->ipc_peer = 0;
            replier->ipc_state = IPC_NONE;
            replier->ipc_recv_async = 0;
            frame->x[0] = (uint64_t)-1;
            ipc_rendezvous_unlock(ipc_irq_state);
            scheduler_thread_release(caller);
            return;
        }
        // Synchronous reply path: copy buffer back before freeing.
        if (replier->ipc_window_paddr && caller->ipc_buf_caller_va
            && caller->ipc_buf_len > 0 && caller->address_space) {
            if (copy_to_user(caller->address_space, caller->ipc_buf_caller_va,
                             physical_to_kernel(replier->ipc_window_paddr),
                             caller->ipc_buf_len) < 0) {
                retval = (uint64_t)-1;
            }
        }
        // Free the buffer page: unmap from replier then release
        ipc_window_unmap(replier);
        ipc_buffer_release(caller->ipc_buf_paddr);
        caller->ipc_buf_paddr = 0;
        caller->ipc_buf_len = 0;
        caller->ipc_buf_caller_va = 0;
        caller->ipc_msg.caller = NULL;

        // Optionally transfer a handle back to the caller
        neva_handle_t caller_new_handle = 0;
        if (reply_handle != 0) {
            caller_new_handle = process_handle_transfer(
                replier, caller, reply_handle, HANDLE_RIGHT_KNOWN_MASK);
        }

        // Atomically stage reply values under caller->state_lock so caller's
        // own CPU commits them on resume with no signal/timeout race (NV-C02).
        if (scheduler_unblock_ipc_reply(caller, BLOCK_REASON_IPC_CALL,
                                        retval, caller_new_handle, 0, 2U)) {
            caller->ipc_state = IPC_NONE;
            caller->ipc_peer = 0;
        } else {
            rollback_handle = caller_new_handle;
        }
    } else {
        // Async reply: find the matching delivered slot
        int was_async = 0;
        for (int s = 0; s < IPC_ASYNC_SLOTS; s++) {
            if (caller->async_slots[s].target_pid == replier->id
                && !caller->async_slots[s].completed
                && caller->async_slots[s].msg.caller == replier) {
                caller->async_slots[s].retval = retval;
                caller->async_slots[s].completed = 1;
                was_async = 1;

                // Free buffer if the async call had one
                if (caller->async_slots[s].buf_paddr) {
                    ipc_window_unmap(replier);
                    ipc_buffer_release(caller->async_slots[s].buf_paddr);
                    caller->async_slots[s].buf_paddr = 0;
                    caller->async_slots[s].buf_len = 0;
                }

                // If caller is blocked in IPC_WAIT for this slot, deliver and
                // free the async slot immediately so it cannot leak.
                if (caller->ipc_state == IPC_ASYNC_WAITING
                    && (caller->ipc_wait_slot == 0xFF
                        || caller->ipc_wait_slot == s)) {
                    uint64_t async_x0 = (caller->ipc_wait_slot == 0xFF)
                        ? (((uint64_t)s << 32) | (retval & 0xFFFFFFFFULL))
                        : retval;
                    if (scheduler_unblock_ipc_reply(
                            caller, BLOCK_REASON_IPC_ASYNC,
                            async_x0, 0, 0, 1U)) {
                        caller->async_slots[s].target_pid = 0;
                        caller->async_slots[s].completed = 0;
                        caller->async_slots[s].msg.caller = NULL;
                        if (caller->async_count > 0) caller->async_count--;
                        caller->ipc_state = IPC_NONE;
                        caller->ipc_peer = 0;
                        caller->ipc_wait_slot = 0xFF;
                    }
                }
                break;
            }
        }
        if (!was_async) {
            ipc_window_unmap(replier);
            replier->ipc_peer = 0;
            replier->ipc_state = IPC_NONE;
            replier->ipc_recv_async = 0;
            frame->x[0] = (uint64_t)-1;
            ipc_rendezvous_unlock(ipc_irq_state);
            scheduler_thread_release(caller);
            return;
        }
    }

    // Clear our own IPC state
    replier->ipc_peer = 0;
    replier->ipc_state = IPC_NONE;
    replier->ipc_recv_async = 0;
    frame->x[0] = 0;
    ipc_rendezvous_unlock(ipc_irq_state);
    if (rollback_handle != NEVA_INVALID_HANDLE) {
        (void)process_handle_release(caller, rollback_handle);
    }
    scheduler_thread_release(caller);
}
