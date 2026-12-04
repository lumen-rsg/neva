#include "service/service_internal.h"

int service_syscall_wait(TrapFrame* frame, NevaThread* caller) {
    if (!frame || !caller
        || (frame->x[0] != UINT64_MAX
            && frame->x[0] >= NEVA_SERVICE_CALLS_PER_PROCESS_MAX)
        || service_deadline_expired(frame->x[1])) {
        frame->x[0] = (uint64_t)(int64_t)(service_deadline_expired(frame->x[1])
            ? NEVA_STATUS_TIMED_OUT : NEVA_STATUS_INVALID_ARGUMENT);
        return 0;
    }
    uint8_t requested = frame->x[0] == UINT64_MAX ? 0xFF : (uint8_t)frame->x[0];
    uint64_t deadline = frame->x[1];
    if (deadline != 0) {
        caller->ipc_state = IPC_ASYNC_WAITING;
        caller->ipc_wait_slot = requested;
        scheduler_block_thread_until(caller, BLOCK_REASON_IPC_ASYNC, deadline);
    }
    NevaServicePort* ports[64] = { 0 };
    uint32_t port_count = 0;
    uint64_t registry_flags = spinlock_acquire_irqsave(&g_port_registry_lock);
    for (uint32_t i = 0; i < 64; i++) {
        if (g_ports[i]) ports[port_count++] =
            (NevaServicePort*)object_acquire(&g_ports[i]->base);
    }
    spinlock_release(&g_port_registry_lock);
    spinlock_irq_restore(registry_flags);
    for (uint32_t p = 0; p < port_count; p++) {
        NevaServicePort* port = ports[p];
        ServiceCall completed = { 0 };
        int found = 0;
        uint64_t flags = spinlock_acquire_irqsave(&port->lock);
        for (uint32_t i = 0; i < port->inflight_limit; i++) {
            ServiceCall* call = &port->calls[i];
            if (call->state == SERVICE_CALL_COMPLETED
                && call->caller_pid == caller->id
                && (requested == 0xFF || requested == call->async_slot)) {
                completed = *call;
                *call = (ServiceCall){ 0 };
                found = 1;
                break;
            }
        }
        spinlock_release(&port->lock);
        spinlock_irq_restore(flags);
        if (found) {
            scheduler_cancel_current_block(caller);
            caller->ipc_state = IPC_NONE;
            caller->ipc_wait_slot = 0xFF;
            service_release_call_resources(port, &completed);
            object_release(&port->base); // Call ownership.
            frame->x[0] = completed.async_slot;
            frame->x[1] = completed.result;
            frame->x[2] = completed.reply_handle;
            for (uint32_t j = p; j < port_count; j++) {
                object_release(&ports[j]->base);
            }
            return 0;
        }
        object_release(&port->base);
    }
    if (deadline == 0) {
        caller->ipc_state = IPC_NONE;
        caller->ipc_wait_slot = 0xFF;
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_WOULD_BLOCK;
        return 0;
    }
    return scheduler_commit_current_block(caller);
}

int service_wait_timed_out(NevaThread* caller, BlockReason reason) {
    if (!caller) return 0;
    if (reason == BLOCK_REASON_IPC_ASYNC) {
        caller->ipc_state = IPC_NONE;
        caller->ipc_wait_slot = 0xFF;
        return 1;
    }
    if (reason != BLOCK_REASON_IPC_CALL) return 0;

    NevaServicePort* ports[64] = { 0 };
    uint32_t port_count = 0;
    uint64_t registry_flags = spinlock_acquire_irqsave(&g_port_registry_lock);
    for (uint32_t i = 0; i < 64; i++) {
        if (g_ports[i]) {
            ports[port_count++] =
                (NevaServicePort*)object_acquire(&g_ports[i]->base);
        }
    }
    spinlock_release(&g_port_registry_lock);
    spinlock_irq_restore(registry_flags);

    int cancelled = 0;
    for (uint32_t p = 0; p < port_count; p++) {
        NevaServicePort* port = ports[p];
        ServiceCall timed_out = { 0 };
        uint32_t server_pid = 0;
        uint64_t flags = spinlock_acquire_irqsave(&port->lock);
        for (uint32_t i = 0; i < port->inflight_limit; i++) {
            ServiceCall* call = &port->calls[i];
            if (call->asynchronous || call->caller_pid != caller->id
                || (call->state != SERVICE_CALL_QUEUED
                    && call->state != SERVICE_CALL_DISPATCHED)) {
                continue;
            }
            timed_out = *call;
            if (call->state == SERVICE_CALL_QUEUED && port->queued_calls > 0) {
                port->queued_calls--;
            }
            if (call->state == SERVICE_CALL_DISPATCHED
                && port->inflight_calls > 0) {
                port->inflight_calls--;
                if (port->current_binding) {
                    server_pid = port->current_binding->owner_pid;
                }
            }
            *call = (ServiceCall){ 0 };
            cancelled = 1;
            break;
        }
        spinlock_release(&port->lock);
        spinlock_irq_restore(flags);
        if (server_pid) {
            NevaThread* server = scheduler_find_by_pid(server_pid);
            if (server && server->service_invocation_id
                              == timed_out.invocation_id) {
                ipc_window_unmap(server);
                service_abort_received_handles(server);
                server->service_binding = NULL;
                server->service_invocation_id = 0;
                server->service_pager_id = 0;
            }
            if (server) scheduler_thread_release(server);
        }
        if (timed_out.invocation_id) {
            service_release_call_resources(port, &timed_out);
            object_release(&port->base); // Call ownership.
        }
        object_release(&port->base); // Registry snapshot.
    }
    return cancelled;
}
