#include "service/service_internal.h"

int service_syscall_reply(TrapFrame* frame, NevaThread* server) {
    if (!frame || !server || frame->x[0] > UINT32_MAX
        || frame->x[3] > UINT32_MAX) {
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
        if (was_cancelled) {
            server->service_binding = NULL;
            server->service_invocation_id = 0;
            server->service_pager_id = 0;
        }
        int unmap_orphan = (!was_cancelled && !server->service_binding
                            && server->service_invocation_id == 0);
        spinlock_release(&port->lock);
        spinlock_irq_restore(flags);
        if (was_cancelled) {
            ipc_window_unmap(server);
            service_abort_received_handles(server);
        } else if (unmap_orphan) {
            ipc_window_unmap(server);
        }
        object_release(object);
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_STALE;
        return 0;
    }
    completed = *call;
    call->state = SERVICE_CALL_REPLYING;
    port->inflight_calls--;
    server->service_binding = NULL;
    server->service_invocation_id = 0;
    server->service_pager_id = 0;
    spinlock_release(&port->lock);
    spinlock_irq_restore(flags);
    ipc_window_unmap(server);
    service_release_borrowed_handles(server);
    service_forget_durable_handles(server);

    NevaThread* caller = completed.pager_delivery
        ? NULL : scheduler_find_by_pid(completed.caller_pid);
    int caller_replaced = 0;
    if (caller && !completed.pager_delivery) {
        NevaThread* caller_leader = thread_process_leader(caller);
        uint32_t current_exec_gen = caller_leader && caller_leader->service_process
            ? __atomic_load_n(&caller_leader->service_process->exec_generation,
                              __ATOMIC_ACQUIRE)
            : 0U;
        if (caller->address_space != completed.caller_address_space
            || current_exec_gen != completed.caller_exec_generation) {
            caller_replaced = 1;
        }
    }
    uint64_t reply_result = frame->x[2];
    if (caller && !caller_replaced && completed.payload_paddr
        && completed.payload_length && completed.payload_writable
        && copy_to_user(caller->address_space,
                        completed.payload_user_vaddr,
                        physical_to_kernel(completed.payload_paddr),
                        completed.payload_length) < 0) {
        reply_result = (uint64_t)(int64_t)NEVA_STATUS_FAULT;
    }
    neva_handle_t reply_handle = NEVA_INVALID_HANDLE;
    if (caller && !caller_replaced && frame->x[3] != NEVA_INVALID_HANDLE) {
        reply_handle = process_handle_transfer(
            server, caller, (neva_handle_t)frame->x[3],
            HANDLE_RIGHT_KNOWN_MASK);
        if (reply_handle != NEVA_INVALID_HANDLE) {
            (void)process_handle_release(server, (neva_handle_t)frame->x[3]);
        } else {
            reply_result = (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
        }
    }
    int committed = 0;
    int found_slot = 0;
    flags = spinlock_acquire_irqsave(&port->lock);
    for (uint32_t i = 0; i < port->inflight_limit; i++) {
        call = &port->calls[i];
        if (call->state != SERVICE_CALL_REPLYING
            || call->invocation_id != invocation) {
            continue;
        }
        found_slot = 1;
        if (caller_replaced) {
            *call = (ServiceCall){ 0 };
        } else if (completed.asynchronous) {
            call->state = SERVICE_CALL_COMPLETED;
            call->result = reply_result;
            call->reply_handle = reply_handle;
            committed = 1;
        } else {
            *call = (ServiceCall){ 0 };
            committed = 1;
        }
        break;
    }
    spinlock_release(&port->lock);
    spinlock_irq_restore(flags);
    if (!committed) {
        if (found_slot && caller_replaced) {
            service_release_call_resources(port, &completed);
            object_release(&port->base);
        }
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
        if (caller
            && !service_wake_sync_caller_thread(caller, reply_result,
                                                reply_handle)
            && reply_handle != NEVA_INVALID_HANDLE) {
            (void)process_handle_release(caller, reply_handle);
        }
        object_release(&port->base);
    } else if (caller) {
        service_try_wake_async_waiter(port, caller, invocation,
                                      completed.async_slot);
    }
    if (caller) scheduler_thread_release(caller);
    object_release(object);
    frame->x[0] = NEVA_STATUS_OK;
    return 0;
}
