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

    if (was_sync) {
        if ((caller->state != THREAD_BLOCKED && caller->state != THREAD_STOPPED)
            || caller->wait.reason != BLOCK_REASON_IPC_CALL
            || caller->ipc_state != IPC_CALLING
            || caller->ipc_peer != replier->id
            || caller->kernel_sp == 0) {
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

        // Unblock the caller with the return value and optional handle
        TrapFrame* caller_frame = (TrapFrame*)(caller->kernel_sp);
        caller_frame->x[0] = retval;
        caller_frame->x[1] = caller_new_handle;
        caller->ipc_state = IPC_NONE;
        caller->ipc_peer = 0;
        scheduler_unblock(caller);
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
                if ((caller->state == THREAD_BLOCKED
                     || caller->state == THREAD_STOPPED)
                    && caller->wait.reason == BLOCK_REASON_IPC_ASYNC
                    && caller->ipc_state == IPC_ASYNC_WAITING
                    && caller->kernel_sp != 0) {
                    if (caller->ipc_wait_slot == 0xFF
                        || caller->ipc_wait_slot == s) {
                        TrapFrame* caller_frame = (TrapFrame*)(caller->kernel_sp);
                        if (caller->ipc_wait_slot == 0xFF) {
                            caller_frame->x[0] =
                                ((uint64_t)s << 32) | (retval & 0xFFFFFFFFULL);
                        } else {
                            caller_frame->x[0] = retval;
                        }
                        caller->async_slots[s].target_pid = 0;
                        caller->async_slots[s].completed = 0;
                        caller->async_slots[s].msg.caller = NULL;
                        if (caller->async_count > 0) caller->async_count--;
                        caller->ipc_state = IPC_NONE;
                        caller->ipc_peer = 0;
                        caller->ipc_wait_slot = 0xFF;
                        scheduler_unblock(caller);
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
    scheduler_thread_release(caller);
}
