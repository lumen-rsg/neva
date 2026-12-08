#include "service/service_internal.h"

int service_syscall_reply(TrapFrame* frame, NevaThread* server) {
    if (!frame || !server || frame->x[0] > UINT32_MAX) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        return 0;
    }
    NevaObject* object = process_handle_acquire_typed(
        server, (neva_handle_t)frame->x[0], HANDLE_RIGHT_WRITE,
        NEVA_OBJECT_SERVICE_BINDING, NULL);
    if (!object) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
        return 0;
    }
    NevaServiceBinding* binding = (NevaServiceBinding*)object;
    NevaServicePort* port = binding->port;
    uint64_t invocation = frame->x[1];
    ServiceCall completed = { 0 };
    uint64_t flags = spinlock_acquire_irqsave(&port->lock);
    ServiceCall* call = NULL;
    for (uint32_t i = 0; i < port->inflight_limit; i++) {
        if (port->calls[i].state == SERVICE_CALL_DISPATCHED
            && port->calls[i].invocation_id == invocation) {
            call = &port->calls[i];
            break;
        }
    }
    if (!call || binding != port->current_binding
        || binding->state != NEVA_SERVICE_BINDING_CURRENT
        || binding->generation != call->binding_generation
        || server->service_binding != binding
        || server->service_invocation_id != invocation) {
        int was_cancelled = (!call && server->service_binding == binding
                             && server->service_invocation_id == invocation);
        spinlock_release(&port->lock);
        spinlock_irq_restore(flags);
        if (was_cancelled) {
            ipc_window_unmap(server);
            server->service_binding = NULL;
            server->service_invocation_id = 0;
            server->service_pager_id = 0;
            service_abort_received_handles(server);
        } else if (!server->service_binding
                   && server->service_invocation_id == 0) {
            ipc_window_unmap(server);
        }
        object_release(object);
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_STALE;
        return 0;
    }
    completed = *call;
    call->state = SERVICE_CALL_REPLYING;
    port->inflight_calls--;
    spinlock_release(&port->lock);
    spinlock_irq_restore(flags);
    ipc_window_unmap(server);
    server->service_binding = NULL;
    server->service_invocation_id = 0;
    server->service_pager_id = 0;
    service_release_borrowed_handles(server);
    service_forget_durable_handles(server);

    NevaThread* caller = completed.pager_delivery
        ? NULL : scheduler_find_by_pid(completed.caller_pid);
    uint64_t reply_result = frame->x[2];
    if (caller && completed.payload_paddr && completed.payload_length
        && copy_to_user(caller->address_space,
                        completed.payload_user_vaddr,
                        physical_to_kernel(completed.payload_paddr),
                        completed.payload_length) < 0) {
        reply_result = (uint64_t)(int64_t)NEVA_STATUS_FAULT;
    }
    neva_handle_t reply_handle = NEVA_INVALID_HANDLE;
    if (caller && frame->x[3] != NEVA_INVALID_HANDLE
        && frame->x[3] <= UINT32_MAX) {
        reply_handle = process_handle_transfer(
            server, caller, (neva_handle_t)frame->x[3],
            HANDLE_RIGHT_KNOWN_MASK);
        if (reply_handle != NEVA_INVALID_HANDLE) {
            (void)process_handle_release(server, (neva_handle_t)frame->x[3]);
        }
    }
    int committed = 0;
    flags = spinlock_acquire_irqsave(&port->lock);
    for (uint32_t i = 0; i < port->inflight_limit; i++) {
        call = &port->calls[i];
        if (call->state != SERVICE_CALL_REPLYING
            || call->invocation_id != invocation) {
            continue;
        }
        if (completed.asynchronous) {
            call->state = SERVICE_CALL_COMPLETED;
            call->result = reply_result;
            call->reply_handle = reply_handle;
        } else {
            *call = (ServiceCall){ 0 };
        }
        committed = 1;
        break;
    }
    spinlock_release(&port->lock);
    spinlock_irq_restore(flags);
    if (!committed) {
        if (caller && reply_handle != NEVA_INVALID_HANDLE) {
            (void)process_handle_release(caller, reply_handle);
        }
        if (caller) scheduler_thread_release(caller);
        object_release(object);
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_CANCELLED;
        return 0;
    }
    if (completed.pager_delivery) {
        NevaStatus completion_status = (int64_t)reply_result <= 0
            ? (NevaStatus)(int64_t)reply_result
            : NEVA_STATUS_INVALID_ARGUMENT;
        service_notify_kernel_completion(
            &completed, completion_status, server);
        service_release_call_resources(port, &completed);
        object_release(&port->base);
    } else if (!completed.asynchronous) {
        service_release_call_resources(port, &completed);
        if (caller) {
            TrapFrame* caller_frame = (TrapFrame*)caller->kernel_sp;
            caller_frame->x[0] = reply_result;
            caller_frame->x[1] = reply_handle;
            scheduler_unblock(caller);
        }
        object_release(&port->base);
    } else if (caller && caller->state == THREAD_BLOCKED
               && caller->ipc_state == IPC_ASYNC_WAITING
               && (caller->ipc_wait_slot == 0xFF
                   || caller->ipc_wait_slot == completed.async_slot)) {
        TrapFrame* caller_frame = (TrapFrame*)caller->kernel_sp;
        caller_frame->x[0] = completed.async_slot;
        caller_frame->x[1] = reply_result;
        caller_frame->x[2] = reply_handle;
        caller->ipc_state = IPC_NONE;
        caller->ipc_wait_slot = 0xFF;
        flags = spinlock_acquire_irqsave(&port->lock);
        ServiceCall* ready = NULL;
        for (uint32_t i = 0; i < port->inflight_limit; i++) {
            if (port->calls[i].state == SERVICE_CALL_COMPLETED
                && port->calls[i].invocation_id == invocation) {
                ready = &port->calls[i];
                break;
            }
        }
        if (ready) *ready = (ServiceCall){ 0 };
        spinlock_release(&port->lock);
        spinlock_irq_restore(flags);
        if (ready) {
            service_release_call_resources(port, &completed);
            object_release(&port->base);
            scheduler_unblock(caller);
        }
    }
    if (caller) scheduler_thread_release(caller);
    object_release(object);
    frame->x[0] = NEVA_STATUS_OK;
    return 0;
}
