#include "service/service_internal.h"

int service_pair_payload_valid(uintptr_t payload, uint32_t length,
                               neva_handle_t first,
                               neva_handle_t second) {
    if (!payload || length < 16U) return 0;
    const uint32_t* words = physical_to_kernel(payload);
    return words[2] == first && words[3] == second;
}

int service_deadline_expired(uint64_t deadline) {
    return deadline != NEVA_DEADLINE_INFINITE
        && deadline <= scheduler_uptime_ms() * 1000000ULL;
}

void service_release_payload(NevaServicePort* port, uintptr_t paddr,
                             uint32_t length) {
    if (paddr) ipc_bounce_release(paddr);
    if (length == 0U) return;
    service_global_payload_release(length);
    uint64_t flags = spinlock_acquire_irqsave(&port->lock);
    if (length <= port->payload_bytes) port->payload_bytes -= length;
    spinlock_release(&port->lock);
    spinlock_irq_restore(flags);
}

void service_release_call_resources(NevaServicePort* port,
                                    const ServiceCall* call) {
    if (!call) return;
    service_release_payload(port, call->payload_paddr, call->payload_length);
    for (uint32_t i = 0; i < NEVA_SERVICE_TRANSFER_MAX; i++) {
        object_release(call->transfer_objects[i]);
    }
}

void service_release_call_resources_no_port_lock(const ServiceCall* call) {
    if (!call) return;
    if (call->payload_paddr) ipc_bounce_release(call->payload_paddr);
    if (call->payload_length > 0U) {
        service_global_payload_release(call->payload_length);
    }
    for (uint32_t i = 0; i < NEVA_SERVICE_TRANSFER_MAX; i++) {
        object_release(call->transfer_objects[i]);
    }
}

void service_release_borrowed_handles(NevaThread* server) {
    if (!server) return;
    for (uint32_t i = 0; i < NEVA_SERVICE_TRANSFER_MAX; i++) {
        neva_handle_t handle = server->service_borrowed_handles[i];
        server->service_borrowed_handles[i] = NEVA_INVALID_HANDLE;
        if (handle != NEVA_INVALID_HANDLE) {
            (void)process_handle_release(server, handle);
        }
    }
}

static void release_durable_handles(NevaThread* server) {
    if (!server) return;
    for (uint32_t i = 0; i < NEVA_SERVICE_TRANSFER_MAX; i++) {
        neva_handle_t handle = server->service_durable_handles[i];
        server->service_durable_handles[i] = NEVA_INVALID_HANDLE;
        if (handle != NEVA_INVALID_HANDLE) {
            (void)process_handle_release(server, handle);
        }
    }
}

void service_forget_durable_handles(NevaThread* server) {
    if (!server) return;
    for (uint32_t i = 0; i < NEVA_SERVICE_TRANSFER_MAX; i++) {
        server->service_durable_handles[i] = NEVA_INVALID_HANDLE;
    }
}

void service_abort_received_handles(NevaThread* server) {
    service_release_borrowed_handles(server);
    release_durable_handles(server);
}

void service_notify_kernel_completion(const ServiceCall* call,
                                      NevaStatus status,
                                      NevaThread* server) {
    if (!call || !call->pager_delivery || !call->kernel_completion) return;
    call->kernel_completion(call->kernel_context, status, server);
}

int service_wake_sync_caller_thread(NevaThread* caller, uint64_t result,
                                    neva_handle_t reply_handle) {
    if (!caller) return 0;
    int woke = 0;
    uint64_t ipc_flags = ipc_rendezvous_lock();
    if ((caller->state == THREAD_BLOCKED || caller->state == THREAD_STOPPED)
        && caller->wait.reason == BLOCK_REASON_IPC_CALL
        && caller->ipc_state == IPC_CALLING
        && caller->kernel_sp != 0) {
        TrapFrame* frame = (TrapFrame*)caller->kernel_sp;
        frame->x[0] = result;
        frame->x[1] = reply_handle;
        caller->ipc_state = IPC_NONE;
        scheduler_unblock(caller);
        woke = 1;
    }
    ipc_rendezvous_unlock(ipc_flags);
    return woke;
}

void service_wake_sync_caller(uint32_t pid, NevaStatus status,
                              neva_handle_t reply_handle) {
    NevaThread* caller = scheduler_find_by_pid(pid);
    if (!caller) return;
    if (!service_wake_sync_caller_thread(caller, (uint64_t)(int64_t)status,
                                         reply_handle)
        && reply_handle != NEVA_INVALID_HANDLE) {
        (void)process_handle_release(caller, reply_handle);
    }
    scheduler_thread_release(caller);
}

void service_try_wake_async_waiter(NevaServicePort* port, NevaThread* caller,
                                   uint64_t invocation, uint8_t async_slot) {
    if (!port || !caller) return;
    ServiceCall ready = { 0 };
    NevaServicePort* slot_port = NULL;
    uint64_t ipc_flags = ipc_rendezvous_lock();
    if ((caller->state == THREAD_BLOCKED || caller->state == THREAD_STOPPED)
        && caller->wait.reason == BLOCK_REASON_IPC_ASYNC
        && caller->ipc_state == IPC_ASYNC_WAITING
        && caller->kernel_sp != 0
        && (caller->ipc_wait_slot == 0xFF
            || caller->ipc_wait_slot == async_slot)) {
        uint64_t flags = spinlock_acquire_irqsave(&port->lock);
        uint32_t idx = service_invocation_slot(invocation);
        if (idx < port->inflight_limit) {
            ServiceCall* call = &port->calls[idx];
            if (call->state == SERVICE_CALL_COMPLETED
                && call->invocation_id == invocation) {
                ready = *call;
                if (ready.payload_length <= port->payload_bytes) {
                    port->payload_bytes -= ready.payload_length;
                }
                service_port_free_slot_locked(port, idx);
            }
        }
        spinlock_release(&port->lock);
        spinlock_irq_restore(flags);
        if (ready.invocation_id != 0) {
            if (ready.async_slot < NEVA_SERVICE_CALLS_PER_PROCESS_MAX
                && caller->service_async_ports[ready.async_slot] == port) {
                slot_port =
                    (NevaServicePort*)caller->service_async_ports[ready.async_slot];
                caller->service_async_ports[ready.async_slot] = NULL;
                caller->service_async_invocations[ready.async_slot] = 0;
            }
            TrapFrame* caller_frame = (TrapFrame*)caller->kernel_sp;
            caller_frame->x[0] = ready.async_slot;
            caller_frame->x[1] = ready.result;
            caller_frame->x[2] = ready.reply_handle;
            caller->ipc_state = IPC_NONE;
            caller->ipc_wait_slot = 0xFF;
            scheduler_unblock(caller);
        }
    }
    ipc_rendezvous_unlock(ipc_flags);
    if (ready.invocation_id != 0) {
        service_release_call_resources_no_port_lock(&ready);
        object_release(&port->base);
        if (slot_port) object_release(&slot_port->base);
    }
}
