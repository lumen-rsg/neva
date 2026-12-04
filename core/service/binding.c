#include "service/service_internal.h"

static uint64_t binding_rpc(NevaObject* object, const NevaMessage* message);

static void binding_destroy(NevaObject* object) {
    NevaServiceBinding* binding = (NevaServiceBinding*)object;
    service_retire_binding(binding);
    object_release(&binding->port->base);
    object_release(&binding->domain->base);
    if (binding->receive_event) object_release(&binding->receive_event->base);
    if (binding->peer_event) object_release(&binding->peer_event->base);
    kfree(binding);
}

const INevaObjectVTable g_binding_vtable = {
    .destroy = binding_destroy,
    .get_type = NULL,
    .rpc = binding_rpc,
};

void service_retire_binding(NevaServiceBinding* binding) {
    if (!binding || !binding->port) return;
    NevaServicePort* port = binding->port;
    uint32_t wake_pids[NEVA_SERVICE_INFLIGHT_MAX] = { 0 };
    NevaStatus wake_status[NEVA_SERVICE_INFLIGHT_MAX] = { 0 };
    ServiceCall completed_sync[NEVA_SERVICE_INFLIGHT_MAX] = { 0 };
    uint32_t wake_count = 0;
    uint32_t release_refs = 0;
    uint32_t async_indices[NEVA_SERVICE_INFLIGHT_MAX] = { 0 };
    uint64_t async_invocations[NEVA_SERVICE_INFLIGHT_MAX] = { 0 };
    uint32_t async_count = 0;

    uint64_t flags = spinlock_acquire_irqsave(&port->lock);
    if (binding->state != NEVA_SERVICE_BINDING_CURRENT
        || port->current_binding != binding
        || binding->generation != port->generation) {
        spinlock_release(&port->lock);
        spinlock_irq_restore(flags);
        return;
    }
    binding->state = NEVA_SERVICE_BINDING_RETIRED;
    port->current_binding = NULL;
    for (uint32_t i = 0; i < port->inflight_limit; i++) {
        ServiceCall* call = &port->calls[i];
        int retire = call->state == SERVICE_CALL_DISPATCHED
            && call->binding_generation == binding->generation;
        if (!retire && call->state == SERVICE_CALL_QUEUED
            && (((port->flags & NEVA_SERVICE_PORT_FLAG_ACTIVATABLE) == 0)
                || call->pager_delivery)) {
            retire = 1;
        }
        if (!retire) continue;
        if (call->state == SERVICE_CALL_QUEUED && port->queued_calls > 0) {
            port->queued_calls--;
        }
        if (call->state == SERVICE_CALL_DISPATCHED && port->inflight_calls > 0) {
            port->inflight_calls--;
        }
        NevaStatus result = call->state == SERVICE_CALL_DISPATCHED
            ? NEVA_STATUS_PEER_RESTARTED : NEVA_STATUS_PEER_CLOSED;
        if (call->asynchronous) {
            call->state = SERVICE_CALL_COMPLETED;
            call->result = (uint64_t)(int64_t)result;
            async_indices[async_count] = i;
            async_invocations[async_count] = call->invocation_id;
            async_count++;
        } else {
            wake_pids[wake_count] = call->caller_pid;
            wake_status[wake_count] = result;
            completed_sync[wake_count] = *call;
            wake_count++;
            *call = (ServiceCall){ 0 };
            release_refs++;
        }
    }
    spinlock_release(&port->lock);
    spinlock_irq_restore(flags);
    if (binding->peer_event) {
        (void)event_complete(
            binding->peer_event,
            (port->flags & NEVA_SERVICE_PORT_FLAG_ACTIVATABLE) != 0
                ? NEVA_STATUS_PEER_RESTARTED : NEVA_STATUS_PEER_CLOSED);
    }
    NevaThread* server = scheduler_find_by_pid(binding->owner_pid);
    if (server && server->service_binding == binding) {
        ipc_window_unmap(server);
        service_abort_received_handles(server);
        server->service_binding = NULL;
        server->service_invocation_id = 0;
        server->service_pager_id = 0;
    }
    for (uint32_t i = 0; i < wake_count; i++) {
        service_notify_kernel_completion(
            &completed_sync[i], wake_status[i], server);
        service_release_call_resources(port, &completed_sync[i]);
        if (!completed_sync[i].pager_delivery) {
            service_wake_sync_caller(wake_pids[i], wake_status[i],
                                     NEVA_INVALID_HANDLE);
        }
    }
    if (server) scheduler_thread_release(server);
    while (release_refs-- > 0) object_release(&port->base);
    for (uint32_t i = 0; i < async_count; i++) {
        NevaThread* caller = NULL;
        flags = spinlock_acquire_irqsave(&port->lock);
        ServiceCall* call = &port->calls[async_indices[i]];
        uint32_t caller_pid = call->state == SERVICE_CALL_COMPLETED
                && call->invocation_id == async_invocations[i]
            ? call->caller_pid : 0;
        uint8_t slot = call->async_slot;
        spinlock_release(&port->lock);
        spinlock_irq_restore(flags);
        if (caller_pid) caller = scheduler_find_by_pid(caller_pid);
        if (!caller) continue;
        if (caller->state == THREAD_BLOCKED
            && caller->ipc_state == IPC_ASYNC_WAITING
            && (caller->ipc_wait_slot == 0xFF
                || caller->ipc_wait_slot == slot)) {
            ServiceCall completed = { 0 };
            flags = spinlock_acquire_irqsave(&port->lock);
            call = &port->calls[async_indices[i]];
            if (call->state == SERVICE_CALL_COMPLETED
                && call->invocation_id == async_invocations[i]) {
                completed = *call;
                *call = (ServiceCall){ 0 };
            }
            spinlock_release(&port->lock);
            spinlock_irq_restore(flags);
            if (completed.invocation_id) {
                TrapFrame* frame = (TrapFrame*)caller->kernel_sp;
                frame->x[0] = completed.async_slot;
                frame->x[1] = completed.result;
                frame->x[2] = NEVA_INVALID_HANDLE;
                caller->ipc_state = IPC_NONE;
                caller->ipc_wait_slot = 0xFF;
                service_release_call_resources(port, &completed);
                object_release(&port->base);
                scheduler_unblock(caller);
            }
        }
        scheduler_thread_release(caller);
    }
}

static uint64_t binding_rpc(NevaObject* object, const NevaMessage* message) {
    NevaServiceBinding* binding = (NevaServiceBinding*)object;
    if (!message || !message->caller || message->caller->id != binding->owner_pid) {
        return (uint64_t)(int64_t)NEVA_STATUS_ACCESS_DENIED;
    }
    if (message->method == SERVICE_BINDING_RPC_UNBIND) {
        if (binding->state != NEVA_SERVICE_BINDING_CURRENT
            || binding->generation != binding->port->generation) {
            return (uint64_t)(int64_t)NEVA_STATUS_STALE;
        }
        service_retire_binding(binding);
        return NEVA_STATUS_OK;
    }
    if (message->method == SERVICE_BINDING_RPC_QUERY) {
        NevaServiceBindingInfoV1 info = {
            .magic = NEVA_BINDING_INFO_MAGIC,
            .version = NEVA_SERVICE_ABI_VERSION,
            .size = sizeof(info),
            .generation = binding->generation,
            .state = binding->state,
            .domain_id = binding->domain->domain_id,
            .inflight_calls = binding->port->inflight_calls,
        };
        return copy_to_rpc(message, (uintptr_t)message->arg0, &info,
                           sizeof(info)) < 0
            ? (uint64_t)(int64_t)NEVA_STATUS_FAULT : NEVA_STATUS_OK;
    }
    if (message->method == SERVICE_BINDING_RPC_REGISTER_PEER_EVENT) {
        if (message->arg1 != 0 || message->arg2 != 0) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaObject* event_object = process_handle_acquire_typed(
            message->caller, (neva_handle_t)message->arg0,
            HANDLE_RIGHT_WRITE, NEVA_OBJECT_EVENT, NULL);
        if (!event_object) {
            return (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
        }
        uint64_t flags = spinlock_acquire_irqsave(&binding->port->lock);
        NevaStatus status = NEVA_STATUS_OK;
        if (binding->state != NEVA_SERVICE_BINDING_CURRENT
            || binding->port->current_binding != binding
            || binding->generation != binding->port->generation) {
            status = NEVA_STATUS_STALE;
        } else if (binding->peer_event) {
            status = NEVA_STATUS_ALREADY_EXISTS;
        } else {
            binding->peer_event = (NevaEvent*)event_object;
            event_object = NULL;
        }
        spinlock_release(&binding->port->lock);
        spinlock_irq_restore(flags);
        object_release(event_object);
        return (uint64_t)(int64_t)status;
    }
    return (uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED;
}
