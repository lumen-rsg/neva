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
    service_port_ensure_init_locked(port);
    if (binding->state != NEVA_SERVICE_BINDING_CURRENT
        || port->current_binding != binding
        || binding->generation != port->generation) {
        spinlock_release(&port->lock);
        spinlock_irq_restore(flags);
        return;
    }
    binding->state = NEVA_SERVICE_BINDING_RETIRED;
    port->current_binding = NULL;
    uint32_t occ = service_port_full_mask(port) & ~port->free_mask;
    while (occ != 0U) {
        uint32_t i = (uint32_t)__builtin_ctz(occ);
        occ &= occ - 1U;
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
            service_port_unlink_queued_locked(port, i);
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
            if (call->payload_length <= port->payload_bytes) {
                port->payload_bytes -= call->payload_length;
            }
            wake_count++;
            service_port_free_slot_locked(port, i);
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
    // Clear active server-side binding references across all threads of the
    // bound process group so no worker retains stale borrowed handles/windows.
    for (int i = 0; i < NEVA_MAX_THREADS; i++) {
        NevaThread* worker = scheduler_get_thread(i);
        if (!worker) continue;
        int matched = 0;
        if (thread_process_leader(worker)->id == binding->owner_pid) {
            flags = spinlock_acquire_irqsave(&port->lock);
            if (worker->service_binding == binding) {
                worker->service_binding = NULL;
                worker->service_invocation_id = 0;
                worker->service_pager_id = 0;
                matched = 1;
            }
            spinlock_release(&port->lock);
            spinlock_irq_restore(flags);
        }
        if (matched) {
            ipc_window_unmap(worker);
            service_abort_received_handles(worker);
        }
        scheduler_thread_release(worker);
    }
    NevaThread* server = scheduler_find_by_pid(binding->owner_pid);
    for (uint32_t i = 0; i < wake_count; i++) {
        service_notify_kernel_completion(
            &completed_sync[i], wake_status[i], server);
        service_release_call_resources_no_port_lock(&completed_sync[i]);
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
        service_try_wake_async_waiter(port, caller, async_invocations[i], slot);
        scheduler_thread_release(caller);
    }
}

static uint64_t binding_rpc(NevaObject* object, const NevaMessage* message) {
    NevaServiceBinding* binding = (NevaServiceBinding*)object;
    if (!message || !message->caller
        || thread_process_leader(message->caller)->id != binding->owner_pid) {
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
