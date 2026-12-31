#include "../trap_internal.h"
#include "handle.h"
#include "ipc_buffer.h"
#include "ipc_endpoint.h"
#include "physical_access.h"
#include "user_access.h"

TrapSyscallResult trap_sys_ipc_call(TrapFrame* frame) {
    NevaThread* caller = scheduler_current_thread();
    if (!caller || frame->x[0] > UINT32_MAX || frame->x[4] > UINT32_MAX
        || frame->x[5] > UINT32_MAX) {
        frame->x[0] = (uint64_t)-1;
        return trap_syscall_continue();
    }
    NevaThread* target = ipc_endpoint_resolve(
        caller, (neva_handle_t)frame->x[0]);

    if (!target || target->state >= THREAD_DYING) {
        if (target) scheduler_thread_release(target);
        frame->x[0] = (uint64_t)-1;
        return trap_syscall_continue();
    }

    neva_handle_t transfer_h = (neva_handle_t)frame->x[4];
    int transfer_requested = transfer_h != 0;
    if (transfer_h != 0) {
        uint32_t transfer_rights = 0;
        if (process_handle_get_rights(caller, transfer_h,
                                      &transfer_rights) < 0
            || (transfer_rights & HANDLE_RIGHT_TRANSFER) == 0) {
            scheduler_thread_release(target);
            frame->x[0] = (uint64_t)-1;
            return trap_syscall_continue();
        }
    }

    // Handle optional data buffer (x5 = buffer length, 0 = none)
    uint32_t buf_len = (uint32_t)frame->x[5];
    uintptr_t buf_va = (uintptr_t)frame->x[2];
    uintptr_t buf_paddr = 0;
    if (buf_len > (MMU_PAGE_SIZE - 8)) {
        scheduler_thread_release(target);
        frame->x[0] = (uint64_t)-1;
        return trap_syscall_continue();
    }
    uintptr_t caller_writable_va = 0;
    if (buf_len > 0) {
        buf_paddr = ipc_buffer_allocate();
        if (buf_paddr == 0
            || copy_from_user(caller->address_space, physical_to_kernel(buf_paddr),
                              buf_va, buf_len) < 0) {
            ipc_buffer_release(buf_paddr);
            scheduler_thread_release(target);
            frame->x[0] = (uint64_t)-1;
            return trap_syscall_continue();
        }
        // Probe write accessibility before acquiring global ipc_rendezvous_lock.
        if (user_range_accessible(caller->address_space, buf_va, buf_len, 1)) {
            caller_writable_va = buf_va;
        }
    }

    // Serialize caller commit with receiver scan-and-block so two CPUs
    // cannot both miss the rendezvous.
    uint64_t ipc_irq_state = ipc_rendezvous_lock();
    if (target->state >= THREAD_DYING) {
        ipc_rendezvous_unlock(ipc_irq_state);
        ipc_buffer_release(buf_paddr);
        scheduler_thread_release(target);
        frame->x[0] = (uint64_t)-1;
        return trap_syscall_continue();
    }

    // Commit IPC state only after all fallible validation and copying.
    caller->ipc_msg.method = (uint32_t)frame->x[1];
    caller->ipc_msg.arg0 = frame->x[2];
    caller->ipc_msg.arg1 = frame->x[3];
    caller->ipc_msg.arg2 = buf_len;
    caller->ipc_msg.caller = NULL;
    caller->ipc_peer = target->id;
    caller->ipc_buf_paddr = buf_paddr;
    caller->ipc_buf_len = buf_len;
    // Read-only buffers are input-only. Writable buffers are copied
    // back on reply after another full destination validation.
    caller->ipc_buf_caller_va = caller_writable_va;
    caller->ipc_transfer_handle = transfer_h;
    caller->ipc_state = IPC_CALLING;
    caller->kernel_sp = (uint64_t)frame;
    scheduler_block_thread(caller, BLOCK_REASON_IPC_CALL);

    if ((target->state == THREAD_BLOCKED || target->state == THREAD_STOPPED)
        && target->wait.reason == BLOCK_REASON_IPC_RECEIVE
        && target->ipc_state == IPC_RECEIVING
        && target->kernel_sp != 0) {
        // Map buffer page FIRST before mutating target state or transferring handles.
        if (caller->ipc_buf_paddr) {
            uintptr_t window_va = 0;
            if (ipc_window_map_at(target, caller->ipc_buf_paddr,
                                  caller->ipc_buf_len, &window_va) < 0) {
                caller->ipc_state = IPC_NONE;
                caller->ipc_peer = 0;
                scheduler_cancel_current_block(caller);
                ipc_buffer_cleanup_thread(caller);
                ipc_rendezvous_unlock(ipc_irq_state);
                scheduler_thread_release(target);
                frame->x[0] = (uint64_t)-1;
                return trap_syscall_continue();
            }
        } else {
            ipc_window_unmap(target);
        }

        // Mark delivered so a concurrent poll/recv cannot replay this message.
        caller->ipc_msg.caller = target;
        target->ipc_state = IPC_NONE;
        target->ipc_recv_async = 0;
        target->ipc_msg = caller->ipc_msg;
        target->ipc_peer = caller->id;

        // Transfer handle into target's table
        if (transfer_requested) {
            target->ipc_transfer_handle =
                process_handle_transfer(caller, target, transfer_h,
                                        HANDLE_RIGHT_KNOWN_MASK);
        } else {
            target->ipc_transfer_handle = 0;
        }

        // Deliver results to target's trap frame
        TrapFrame* target_frame = (TrapFrame*)(target->kernel_sp);
        target_frame->x[1] = target->ipc_msg.method;
        target_frame->x[2] = target->ipc_msg.arg0;
        target_frame->x[3] = target->ipc_msg.arg1;
        target_frame->x[4] = target->ipc_transfer_handle;
        target_frame->x[0] = caller->id; // from_pid
        target_frame->x[5] = caller->ipc_buf_len;

        scheduler_unblock(target);
    } else {
        trap_ipc_note_queued_sync(target->id, caller->id);
    }

    ipc_rendezvous_unlock(ipc_irq_state);
    scheduler_thread_release(target);

    if (scheduler_commit_current_block(caller)) {
        return trap_syscall_switch(scheduler_switch((uint64_t)frame));
    }
    return trap_syscall_continue();
}

void trap_sys_ipc_async_call(TrapFrame* frame) {
    NevaThread* caller = scheduler_current_thread();
    if (!caller || frame->x[0] > UINT32_MAX || frame->x[4] > UINT32_MAX
        || frame->x[5] > UINT32_MAX) {
        frame->x[0] = (uint64_t)-1;
        return;
    }
    NevaThread* target = ipc_endpoint_resolve(
        caller, (neva_handle_t)frame->x[0]);

    if (!target || target->state >= THREAD_DYING) {
        if (target) scheduler_thread_release(target);
        frame->x[0] = (uint64_t)-1;
        return;
    }

    // Handle optional handle transfer
    neva_handle_t transfer_h = (neva_handle_t)frame->x[4];
    if (transfer_h != 0) {
        uint32_t transfer_rights = 0;
        if (process_handle_get_rights(caller, transfer_h,
                                      &transfer_rights) < 0
            || (transfer_rights & HANDLE_RIGHT_TRANSFER) == 0) {
            scheduler_thread_release(target);
            frame->x[0] = (uint64_t)-1;
            return;
        }
    }

    // Handle optional data buffer (x5)
    uint32_t buf_len = (uint32_t)frame->x[5];
    uintptr_t buf_paddr = 0;
    if (buf_len > (MMU_PAGE_SIZE - 8)) {
        scheduler_thread_release(target);
        frame->x[0] = (uint64_t)-1;
        return;
    }
    if (buf_len > 0) {
        buf_paddr = ipc_buffer_allocate();
        if (buf_paddr == 0
            || copy_from_user(caller->address_space, physical_to_kernel(buf_paddr),
                              (uintptr_t)frame->x[2], buf_len) < 0) {
            ipc_buffer_release(buf_paddr);
            scheduler_thread_release(target);
            frame->x[0] = (uint64_t)-1;
            return;
        }
    }

    uint64_t ipc_irq_state = ipc_rendezvous_lock();
    if (target->state >= THREAD_DYING) {
        ipc_rendezvous_unlock(ipc_irq_state);
        ipc_buffer_release(buf_paddr);
        scheduler_thread_release(target);
        frame->x[0] = (uint64_t)-1;
        return;
    }

    // Find a free async slot under ipc_rendezvous_lock
    int slot_idx = -1;
    for (int s = 0; s < IPC_ASYNC_SLOTS; s++) {
        if (caller->async_slots[s].target_pid == 0) {
            slot_idx = s;
            break;
        }
    }
    if (slot_idx < 0) {
        ipc_rendezvous_unlock(ipc_irq_state);
        ipc_buffer_release(buf_paddr);
        scheduler_thread_release(target);
        frame->x[0] = (uint64_t)-1;
        return;
    }

    // Commit the slot only after validation succeeds.
    AsyncIpcSlot* slot = &caller->async_slots[slot_idx];
    slot->target_pid = target->id;
    slot->msg.method = (uint32_t)frame->x[1];
    slot->msg.arg0 = frame->x[2];
    slot->msg.arg1 = frame->x[3];
    slot->msg.arg2 = buf_len;
    slot->msg.caller = NULL;
    slot->transfer_handle = transfer_h;
    slot->buf_paddr = buf_paddr;
    slot->buf_len = buf_len;
    slot->retval = 0;
    slot->completed = 0;
    caller->async_count++;

    // If target is already RECEIVING, deliver immediately
    if ((target->state == THREAD_BLOCKED || target->state == THREAD_STOPPED)
        && target->wait.reason == BLOCK_REASON_IPC_RECEIVE
        && target->ipc_state == IPC_RECEIVING
        && target->kernel_sp != 0) {
        // Map buffer FIRST before mutating target state or transferring handles.
        uint32_t delivered_len = 0;
        if (slot->buf_paddr && target->address_space) {
            uintptr_t window_va = 0;
            if (ipc_window_map_at(target, slot->buf_paddr,
                                  slot->buf_len, &window_va) < 0) {
                ipc_buffer_release(slot->buf_paddr);
                slot->buf_paddr = 0;
                slot->buf_len = 0;
                slot->target_pid = 0;
                caller->async_count--;
                ipc_rendezvous_unlock(ipc_irq_state);
                scheduler_thread_release(target);
                frame->x[0] = (uint64_t)-1;
                return;
            }
            delivered_len = slot->buf_len;
        } else {
            ipc_window_unmap(target);
        }

        slot->msg.caller = target;
        target->ipc_state = IPC_NONE;
        TrapFrame* target_frame = (TrapFrame*)(target->kernel_sp);
        target_frame->x[0] = caller->id;
        target_frame->x[1] = slot->msg.method;
        target_frame->x[2] = slot->msg.arg0;
        target_frame->x[3] = slot->msg.arg1;

        // Transfer handle into target's table
        if (slot->transfer_handle != 0) {
            target_frame->x[4] = process_handle_transfer(
                caller, target, slot->transfer_handle,
                HANDLE_RIGHT_KNOWN_MASK);
        } else {
            target_frame->x[4] = 0;
        }
        target_frame->x[5] = delivered_len;

        target->ipc_peer = caller->id;
        target->ipc_recv_async = 1;  // So REPLY takes the async path
        scheduler_unblock(target);
    } else {
        trap_ipc_note_queued_async(target->id, caller->id);
    }

    // Return slot index — caller continues executing
    frame->x[0] = (uint64_t)slot_idx;
    ipc_rendezvous_unlock(ipc_irq_state);
    scheduler_thread_release(target);
}

void trap_sys_ipc_endpoint_create(TrapFrame* frame) {
    NevaThread* current = scheduler_current_thread();
    NevaObject* endpoint = ipc_endpoint_create(current->id);
    if (!endpoint) {
        frame->x[0] = NEVA_INVALID_HANDLE;
        return;
    }
    neva_handle_t handle = process_handle_register(
        current, endpoint, HANDLE_RIGHT_WRITE | HANDLE_RIGHT_TRANSFER);
    if (handle == NEVA_INVALID_HANDLE) {
        endpoint->vtable->destroy(endpoint);
    }
    frame->x[0] = handle;
}
