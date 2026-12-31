#include "../trap_internal.h"
#include "handle.h"
#include "ipc_buffer.h"

extern NevaThread* scheduler_get_thread(int idx);

// Lightweight pending-sender hints protected by ipc_rendezvous_lock().
// Eliminates O(NEVA_MAX_THREADS) = 2,048+ global g_sched_lock scans on empty
// SYS_IPC_RECV / SYS_IPC_POLL calls without modifying NevaThread layout.
#define LEGACY_IPC_PENDING_CAP 32U

typedef struct {
    uint32_t target_pid;
    uint32_t sender_pid;
} LegacyIpcPendingEntry;

static LegacyIpcPendingEntry g_pending_sync[LEGACY_IPC_PENDING_CAP];
static uint32_t g_pending_sync_count = 0U;
static uint32_t g_pending_sync_overflow = 0U;

static LegacyIpcPendingEntry g_pending_async[LEGACY_IPC_PENDING_CAP];
static uint32_t g_pending_async_count = 0U;
static uint32_t g_pending_async_overflow = 0U;

static void ipc_compact_sync_pending(void) {
    for (uint32_t i = 0U; i < g_pending_sync_count; ) {
        NevaThread* t = scheduler_find_by_pid(g_pending_sync[i].sender_pid);
        int live = 0;
        if (t) {
            live = (t->state == THREAD_BLOCKED || t->state == THREAD_STOPPED)
                && t->wait.reason == BLOCK_REASON_IPC_CALL
                && t->ipc_state == IPC_CALLING
                && t->ipc_peer == g_pending_sync[i].target_pid
                && t->ipc_msg.caller == NULL;
            scheduler_thread_release(t);
        }
        if (live) {
            i++;
        } else {
            g_pending_sync[i] = g_pending_sync[g_pending_sync_count - 1U];
            g_pending_sync_count--;
        }
    }
}

static void ipc_compact_async_pending(void) {
    for (uint32_t i = 0U; i < g_pending_async_count; ) {
        NevaThread* t = scheduler_find_by_pid(g_pending_async[i].sender_pid);
        int live = 0;
        if (t) {
            for (int s = 0; s < IPC_ASYNC_SLOTS; s++) {
                if (t->async_slots[s].target_pid == g_pending_async[i].target_pid
                    && !t->async_slots[s].completed
                    && t->async_slots[s].msg.caller == NULL) {
                    live = 1;
                    break;
                }
            }
            scheduler_thread_release(t);
        }
        if (live) {
            i++;
        } else {
            g_pending_async[i] = g_pending_async[g_pending_async_count - 1U];
            g_pending_async_count--;
        }
    }
}

void trap_ipc_note_queued_sync(uint32_t target_pid, uint32_t sender_pid) {
    if (g_pending_sync_count == LEGACY_IPC_PENDING_CAP) {
        ipc_compact_sync_pending();
    }
    if (g_pending_sync_count < LEGACY_IPC_PENDING_CAP) {
        g_pending_sync[g_pending_sync_count].target_pid = target_pid;
        g_pending_sync[g_pending_sync_count].sender_pid = sender_pid;
        g_pending_sync_count++;
    } else {
        g_pending_sync_overflow++;
    }
}

void trap_ipc_note_queued_async(uint32_t target_pid, uint32_t sender_pid) {
    if (g_pending_async_count == LEGACY_IPC_PENDING_CAP) {
        ipc_compact_async_pending();
    }
    if (g_pending_async_count < LEGACY_IPC_PENDING_CAP) {
        g_pending_async[g_pending_async_count].target_pid = target_pid;
        g_pending_async[g_pending_async_count].sender_pid = sender_pid;
        g_pending_async_count++;
    } else {
        g_pending_async_overflow++;
    }
}

static NevaThread* ipc_find_sync_sender(uint32_t receiver_id) {
    if (g_pending_sync_count == 0U && g_pending_sync_overflow == 0U) {
        return NULL;
    }

    for (uint32_t idx = 0U; idx < g_pending_sync_count; ) {
        if (g_pending_sync[idx].target_pid != receiver_id) {
            idx++;
            continue;
        }
        uint32_t sender_pid = g_pending_sync[idx].sender_pid;
        g_pending_sync[idx] = g_pending_sync[g_pending_sync_count - 1U];
        g_pending_sync_count--;

        NevaThread* t = scheduler_find_by_pid(sender_pid);
        if (t) {
            if ((t->state == THREAD_BLOCKED || t->state == THREAD_STOPPED)
                && t->wait.reason == BLOCK_REASON_IPC_CALL
                && t->ipc_state == IPC_CALLING
                && t->ipc_peer == receiver_id && t->ipc_msg.caller == NULL) {
                return t;
            }
            scheduler_thread_release(t);
        }
    }

    if (g_pending_sync_overflow == 0U) {
        return NULL;
    }

    int any_other_queued = 0;
    for (uint32_t i = 0; i < NEVA_MAX_THREADS; i++) {
        NevaThread* t = scheduler_get_thread(i);
        if (!t) continue;
        if ((t->state == THREAD_BLOCKED || t->state == THREAD_STOPPED)
            && t->wait.reason == BLOCK_REASON_IPC_CALL
            && t->ipc_state == IPC_CALLING
            && t->ipc_msg.caller == NULL) {
            if (t->ipc_peer == receiver_id) {
                if (g_pending_sync_overflow > 0U) g_pending_sync_overflow--;
                return t;
            }
            any_other_queued = 1;
        }
        scheduler_thread_release(t);
    }
    if (!any_other_queued) {
        g_pending_sync_overflow = 0U;
    }
    return NULL;
}

static NevaThread* ipc_find_async_sender(uint32_t receiver_id, int* out_slot) {
    if (g_pending_async_count == 0U && g_pending_async_overflow == 0U) {
        return NULL;
    }

    for (uint32_t idx = 0U; idx < g_pending_async_count; ) {
        if (g_pending_async[idx].target_pid != receiver_id) {
            idx++;
            continue;
        }
        uint32_t sender_pid = g_pending_async[idx].sender_pid;
        g_pending_async[idx] = g_pending_async[g_pending_async_count - 1U];
        g_pending_async_count--;

        NevaThread* t = scheduler_find_by_pid(sender_pid);
        if (t) {
            for (int s = 0; s < IPC_ASYNC_SLOTS; s++) {
                if (t->async_slots[s].target_pid == receiver_id
                    && !t->async_slots[s].completed
                    && t->async_slots[s].msg.caller == NULL) {
                    *out_slot = s;
                    return t;
                }
            }
            scheduler_thread_release(t);
        }
    }

    if (g_pending_async_overflow == 0U) {
        return NULL;
    }

    int any_other_queued = 0;
    for (uint32_t i = 0; i < NEVA_MAX_THREADS; i++) {
        NevaThread* t = scheduler_get_thread(i);
        if (!t) continue;
        for (int s = 0; s < IPC_ASYNC_SLOTS; s++) {
            if (t->async_slots[s].target_pid != 0U
                && !t->async_slots[s].completed
                && t->async_slots[s].msg.caller == NULL) {
                if (t->async_slots[s].target_pid == receiver_id) {
                    if (g_pending_async_overflow > 0U) g_pending_async_overflow--;
                    *out_slot = s;
                    return t;
                }
                any_other_queued = 1;
            }
        }
        scheduler_thread_release(t);
    }
    if (!any_other_queued) {
        g_pending_async_overflow = 0U;
    }
    return NULL;
}

static void ipc_deliver_sync_sender(TrapFrame* frame, NevaThread* receiver,
                                    NevaThread* sender) {
    uint32_t delivered_len = 0;
    if (sender->ipc_buf_paddr && receiver->address_space) {
        uintptr_t window_va = 0;
        if (ipc_window_map_at(receiver, sender->ipc_buf_paddr,
                              sender->ipc_buf_len, &window_va) < 0) {
            // Re-record sender since delivery did not consume it.
            trap_ipc_note_queued_sync(receiver->id, sender->id);
            frame->x[0] = (uint64_t)-1;
            frame->x[4] = 0;
            frame->x[5] = 0;
            return;
        }
        delivered_len = sender->ipc_buf_len;
    } else {
        ipc_window_unmap(receiver);
    }

    sender->ipc_msg.caller = receiver;
    frame->x[0] = sender->id;              // from_pid
    frame->x[1] = sender->ipc_msg.method;
    frame->x[2] = sender->ipc_msg.arg0;
    frame->x[3] = sender->ipc_msg.arg1;
    if (sender->ipc_transfer_handle != 0) {
        frame->x[4] = process_handle_transfer(
            sender, receiver, sender->ipc_transfer_handle,
            HANDLE_RIGHT_KNOWN_MASK);
    } else {
        frame->x[4] = 0;
    }
    frame->x[5] = delivered_len;

    // Store who sent this, so REPLY can unblock them
    receiver->ipc_peer = sender->id;
    receiver->ipc_recv_async = 0;
}

static void ipc_deliver_async_sender(TrapFrame* frame, NevaThread* receiver,
                                     NevaThread* async_sender, int slot_idx) {
    AsyncIpcSlot* slot = &async_sender->async_slots[slot_idx];
    uint32_t delivered_len = 0;
    if (slot->buf_paddr && receiver->address_space) {
        uintptr_t window_va = 0;
        if (ipc_window_map_at(receiver, slot->buf_paddr,
                              slot->buf_len, &window_va) < 0) {
            // Re-record sender since delivery did not consume this async slot.
            trap_ipc_note_queued_async(receiver->id, async_sender->id);
            frame->x[0] = (uint64_t)-1;
            frame->x[4] = 0;
            frame->x[5] = 0;
            return;
        }
        delivered_len = slot->buf_len;
    } else {
        ipc_window_unmap(receiver);
    }

    slot->msg.caller = receiver;
    frame->x[0] = async_sender->id;        // from_pid
    frame->x[1] = slot->msg.method;
    frame->x[2] = slot->msg.arg0;
    frame->x[3] = slot->msg.arg1;
    if (slot->transfer_handle != 0) {
        frame->x[4] = process_handle_transfer(
            async_sender, receiver, slot->transfer_handle,
            HANDLE_RIGHT_KNOWN_MASK);
    } else {
        frame->x[4] = 0;
    }
    frame->x[5] = delivered_len;

    // Store who sent this so REPLY routes to the async slot
    receiver->ipc_peer = async_sender->id;
    receiver->ipc_recv_async = 1;
}

TrapSyscallResult trap_sys_ipc_recv(TrapFrame* frame) {
    NevaThread* receiver = scheduler_current_thread();
    uint64_t ipc_irq_state = ipc_rendezvous_lock();

    NevaThread* sender = ipc_find_sync_sender(receiver->id);
    int async_slot_idx = -1;
    NevaThread* async_sender = sender
        ? NULL : ipc_find_async_sender(receiver->id, &async_slot_idx);

    if (sender) {
        ipc_deliver_sync_sender(frame, receiver, sender);
        scheduler_thread_release(sender);
    } else if (async_sender && async_slot_idx >= 0) {
        ipc_deliver_async_sender(frame, receiver, async_sender, async_slot_idx);
        scheduler_thread_release(async_sender);
    } else {
        // No sender waiting — block until one arrives
        receiver->ipc_state = IPC_RECEIVING;
        receiver->kernel_sp = (uint64_t)frame;
        scheduler_block_thread(receiver, BLOCK_REASON_IPC_RECEIVE);
        ipc_rendezvous_unlock(ipc_irq_state);
        if (scheduler_commit_current_block(receiver)) {
            return trap_syscall_switch(scheduler_switch((uint64_t)frame));
        }
        return trap_syscall_continue();
    }

    ipc_rendezvous_unlock(ipc_irq_state);
    return trap_syscall_continue();
}

void trap_sys_ipc_poll(TrapFrame* frame) {
    NevaThread* receiver = scheduler_current_thread();
    uint64_t ipc_irq_state = ipc_rendezvous_lock();

    NevaThread* sender = ipc_find_sync_sender(receiver->id);
    int async_slot_idx = -1;
    NevaThread* async_sender = sender
        ? NULL : ipc_find_async_sender(receiver->id, &async_slot_idx);

    if (sender) {
        ipc_deliver_sync_sender(frame, receiver, sender);
        scheduler_thread_release(sender);
    } else if (async_sender && async_slot_idx >= 0) {
        ipc_deliver_async_sender(frame, receiver, async_sender, async_slot_idx);
        scheduler_thread_release(async_sender);
    } else {
        // No sender waiting — return -1 without blocking
        frame->x[0] = (uint64_t)-1;
        frame->x[1] = 0;
        frame->x[2] = 0;
        frame->x[3] = 0;
        frame->x[4] = 0;
        frame->x[5] = 0;
    }

    ipc_rendezvous_unlock(ipc_irq_state);
}
