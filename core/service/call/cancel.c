#include "service/service_internal.h"

void service_cancel_calls(uint32_t process_id) {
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

    for (uint32_t p = 0; p < port_count; p++) {
        NevaServicePort* port = ports[p];
        ServiceCall cancelled[NEVA_SERVICE_CALLS_PER_PROCESS_MAX] = { 0 };
        uint32_t cancelled_count = 0;
        uint32_t server_pid = 0;
        uint64_t flags = spinlock_acquire_irqsave(&port->lock);
        for (uint32_t i = 0; i < port->inflight_limit; i++) {
            ServiceCall* call = &port->calls[i];
            if (call->state == SERVICE_CALL_FREE
                || call->caller_pid != process_id) {
                continue;
            }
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
            if (cancelled_count < NEVA_SERVICE_CALLS_PER_PROCESS_MAX) {
                cancelled[cancelled_count++] = *call;
            }
            *call = (ServiceCall){ 0 };
        }
        spinlock_release(&port->lock);
        spinlock_irq_restore(flags);
        if (server_pid) {
            NevaThread* server = scheduler_find_by_pid(server_pid);
            if (server) {
                ipc_window_unmap(server);
                service_abort_received_handles(server);
                server->service_binding = NULL;
                server->service_invocation_id = 0;
                server->service_pager_id = 0;
                scheduler_thread_release(server);
            }
        }
        for (uint32_t i = 0; i < cancelled_count; i++) {
            service_release_call_resources(port, &cancelled[i]);
            object_release(&port->base);
        }
        object_release(&port->base);
    }
}

void service_fail_dispatched_call(NevaServicePort* port,
                                  const ServiceCall* delivered,
                                  NevaStatus status) {
    ServiceCall completed = { 0 };
    uint32_t index = port->inflight_limit;
    uint64_t flags = spinlock_acquire_irqsave(&port->lock);
    for (uint32_t i = 0; i < port->inflight_limit; i++) {
        ServiceCall* call = &port->calls[i];
        if (call->state == SERVICE_CALL_DISPATCHED
            && call->invocation_id == delivered->invocation_id) {
            completed = *call;
            index = i;
            if (call->asynchronous) {
                call->state = SERVICE_CALL_COMPLETED;
                call->result = (uint64_t)(int64_t)status;
            } else {
                *call = (ServiceCall){ 0 };
            }
            if (port->inflight_calls > 0) port->inflight_calls--;
            break;
        }
    }
    spinlock_release(&port->lock);
    spinlock_irq_restore(flags);
    if (index == port->inflight_limit) return;
    if (!completed.asynchronous) {
        service_notify_kernel_completion(&completed, status, NULL);
        service_release_call_resources(port, &completed);
        if (!completed.pager_delivery) {
            service_wake_sync_caller(completed.caller_pid, status,
                                     NEVA_INVALID_HANDLE);
        }
        object_release(&port->base);
        return;
    }

    NevaThread* caller = completed.pager_delivery
        ? NULL : scheduler_find_by_pid(completed.caller_pid);
    if (!caller) {
        service_cancel_calls(completed.caller_pid);
        return;
    }
    if (caller->state == THREAD_BLOCKED
        && caller->ipc_state == IPC_ASYNC_WAITING
        && (caller->ipc_wait_slot == 0xFF
            || caller->ipc_wait_slot == completed.async_slot)) {
        ServiceCall ready = { 0 };
        flags = spinlock_acquire_irqsave(&port->lock);
        ServiceCall* call = &port->calls[index];
        if (call->state == SERVICE_CALL_COMPLETED
            && call->invocation_id == completed.invocation_id) {
            ready = *call;
            *call = (ServiceCall){ 0 };
        }
        spinlock_release(&port->lock);
        spinlock_irq_restore(flags);
        if (ready.invocation_id) {
            TrapFrame* caller_frame = (TrapFrame*)caller->kernel_sp;
            caller_frame->x[0] = ready.async_slot;
            caller_frame->x[1] = ready.result;
            caller_frame->x[2] = NEVA_INVALID_HANDLE;
            caller->ipc_state = IPC_NONE;
            caller->ipc_wait_slot = 0xFF;
            service_release_call_resources(port, &ready);
            object_release(&port->base);
            scheduler_unblock(caller);
        }
    }
    scheduler_thread_release(caller);
}
