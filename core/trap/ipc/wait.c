#include "../trap_internal.h"
#include "ipc_buffer.h"

TrapSyscallResult trap_sys_ipc_wait(TrapFrame* frame) {
    NevaThread* waiter = scheduler_current_thread();
    uint64_t slot_param = frame->x[0];
    uint64_t ipc_irq_state = ipc_rendezvous_lock();

    if (slot_param == (uint64_t)-1) {
        // Wait for any completed async slot
        for (int s = 0; s < IPC_ASYNC_SLOTS; s++) {
            if (waiter->async_slots[s].target_pid != 0
                && waiter->async_slots[s].completed) {
                uint64_t ret = ((uint64_t)s << 32)
                    | (waiter->async_slots[s].retval & 0xFFFFFFFFULL);
                if (waiter->async_slots[s].buf_paddr) {
                    ipc_buffer_release(waiter->async_slots[s].buf_paddr);
                    waiter->async_slots[s].buf_paddr = 0;
                    waiter->async_slots[s].buf_len = 0;
                }
                waiter->async_slots[s].target_pid = 0;
                waiter->async_slots[s].completed = 0;
                waiter->async_slots[s].msg.caller = NULL;
                if (waiter->async_count > 0) waiter->async_count--;
                frame->x[0] = ret;
                ipc_rendezvous_unlock(ipc_irq_state);
                return trap_syscall_continue();
            }
        }
        // No completed slot yet — block
        waiter->ipc_state = IPC_ASYNC_WAITING;
        waiter->ipc_wait_slot = 0xFF;
        waiter->kernel_sp = (uint64_t)frame;
        __atomic_store_n(&waiter->ipc_reply_staged, 0U, __ATOMIC_RELEASE);
        scheduler_block_thread(waiter, BLOCK_REASON_IPC_ASYNC);
        ipc_rendezvous_unlock(ipc_irq_state);
        if (scheduler_commit_current_block(waiter)) {
            return trap_syscall_switch(scheduler_switch((uint64_t)frame));
        }
        return trap_syscall_continue();
    }

    if (slot_param >= IPC_ASYNC_SLOTS
        || waiter->async_slots[slot_param].target_pid == 0) {
        frame->x[0] = (uint64_t)-1;
        ipc_rendezvous_unlock(ipc_irq_state);
        return trap_syscall_continue();
    }
    int s = (int)slot_param;
    if (waiter->async_slots[s].completed) {
        uint64_t ret = waiter->async_slots[s].retval;
        if (waiter->async_slots[s].buf_paddr) {
            ipc_buffer_release(waiter->async_slots[s].buf_paddr);
            waiter->async_slots[s].buf_paddr = 0;
            waiter->async_slots[s].buf_len = 0;
        }
        waiter->async_slots[s].target_pid = 0;
        waiter->async_slots[s].completed = 0;
        waiter->async_slots[s].msg.caller = NULL;
        if (waiter->async_count > 0) waiter->async_count--;
        frame->x[0] = ret;
        ipc_rendezvous_unlock(ipc_irq_state);
        return trap_syscall_continue();
    }

    // Block waiting for this specific slot
    waiter->ipc_state = IPC_ASYNC_WAITING;
    waiter->ipc_wait_slot = (uint8_t)s;
    waiter->kernel_sp = (uint64_t)frame;
    __atomic_store_n(&waiter->ipc_reply_staged, 0U, __ATOMIC_RELEASE);
    scheduler_block_thread(waiter, BLOCK_REASON_IPC_ASYNC);
    ipc_rendezvous_unlock(ipc_irq_state);
    if (scheduler_commit_current_block(waiter)) {
        return trap_syscall_switch(scheduler_switch((uint64_t)frame));
    }
    return trap_syscall_continue();
}
