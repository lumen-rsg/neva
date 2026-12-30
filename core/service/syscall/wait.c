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
    uint8_t first_slot = requested == 0xFF ? 0U : requested;
    uint8_t end_slot = requested == 0xFF
        ? NEVA_SERVICE_CALLS_PER_PROCESS_MAX : (uint8_t)(requested + 1U);

    // O(1) per-thread async slot scan under ipc_rendezvous_lock (PERF-04):
    // checks only ports with active calls for this thread, avoiding any scan
    // of the global 64-port registry or cap_lock refcount trips.
    ServiceCall completed = { 0 };
    NevaServicePort* found_port = NULL;
    uint64_t ipc_flags = ipc_rendezvous_lock();
    for (uint8_t slot = first_slot; slot < end_slot; slot++) {
        NevaServicePort* port =
            (NevaServicePort*)caller->service_async_ports[slot];
        if (!port) continue;
        uint64_t flags = spinlock_acquire_irqsave(&port->lock);
        for (uint32_t i = 0; i < port->inflight_limit; i++) {
            ServiceCall* call = &port->calls[i];
            if (call->state == SERVICE_CALL_COMPLETED
                && call->caller_pid == caller->id
                && call->async_slot == slot) {
                completed = *call;
                *call = (ServiceCall){ 0 };
                found_port = port;
                break;
            }
        }
        spinlock_release(&port->lock);
        spinlock_irq_restore(flags);
        if (found_port) {
            caller->service_async_ports[slot] = NULL;
            caller->service_async_invocations[slot] = 0;
            break;
        }
    }
    if (!found_port && deadline != 0) {
        caller->kernel_sp = (uint64_t)frame;
        caller->ipc_state = IPC_ASYNC_WAITING;
        caller->ipc_wait_slot = requested;
        scheduler_block_thread_until(caller, BLOCK_REASON_IPC_ASYNC, deadline);
    }
    ipc_rendezvous_unlock(ipc_flags);

    if (found_port) {
        service_release_call_resources(found_port, &completed);
        object_release(&found_port->base); // Call ownership.
        object_release(&found_port->base); // Async slot ownership.
        frame->x[0] = completed.async_slot;
        frame->x[1] = completed.result;
        frame->x[2] = completed.reply_handle;
        return 0;
    }
    if (deadline == 0) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_WOULD_BLOCK;
        return 0;
    }
    return scheduler_commit_current_block(caller);
}

int service_wait_timed_out(NevaThread* caller, BlockReason reason) {
    if (!caller) return 0;
    if (reason == BLOCK_REASON_IPC_ASYNC) {
        uint64_t ipc_flags = ipc_rendezvous_lock();
        caller->ipc_state = IPC_NONE;
        caller->ipc_wait_slot = 0xFF;
        ipc_rendezvous_unlock(ipc_flags);
        return 1;
    }
    if (reason != BLOCK_REASON_IPC_CALL) return 0;
    {
        uint64_t ipc_flags = ipc_rendezvous_lock();
        if (caller->ipc_state == IPC_CALLING && caller->ipc_peer == 0) {
            caller->ipc_state = IPC_NONE;
        }
        ipc_rendezvous_unlock(ipc_flags);
    }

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
            }
            *call = (ServiceCall){ 0 };
            cancelled = 1;
            break;
        }
        spinlock_release(&port->lock);
        spinlock_irq_restore(flags);
        if (timed_out.invocation_id) {
            service_release_call_resources(port, &timed_out);
            object_release(&port->base); // Call ownership.
        }
        object_release(&port->base); // Registry snapshot.
    }
    return cancelled;
}
