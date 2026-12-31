#include "service/service_internal.h"

void service_release_thread_async_slots(NevaThread* thread) {
    if (!thread) return;
    NevaServicePort* released[NEVA_SERVICE_CALLS_PER_PROCESS_MAX] = { 0 };
    uint64_t ipc_flags = ipc_rendezvous_lock();
    for (uint32_t s = 0; s < NEVA_SERVICE_CALLS_PER_PROCESS_MAX; s++) {
        released[s] = (NevaServicePort*)thread->service_async_ports[s];
        thread->service_async_ports[s] = NULL;
        thread->service_async_invocations[s] = 0;
    }
    thread->service_recv_resume_handle = NEVA_INVALID_HANDLE;
    thread->waitset_resume_handle = NEVA_INVALID_HANDLE;
    __atomic_store_n(&thread->ipc_reply_staged, 0U, __ATOMIC_RELEASE);
    ipc_rendezvous_unlock(ipc_flags);
    for (uint32_t s = 0; s < NEVA_SERVICE_CALLS_PER_PROCESS_MAX; s++) {
        if (released[s]) object_release(&released[s]->base);
    }
}

void service_cancel_calls(uint32_t process_id) {
    NevaThread* owner = scheduler_find_by_pid(process_id);
    if (owner) {
        service_release_thread_async_slots(owner);
        scheduler_thread_release(owner);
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

    for (uint32_t p = 0; p < port_count; p++) {
        NevaServicePort* port = ports[p];
        ServiceCall cancelled[NEVA_SERVICE_CALLS_PER_PROCESS_MAX] = { 0 };
        uint32_t cancelled_count = 0;
        uint64_t flags = spinlock_acquire_irqsave(&port->lock);
        service_port_ensure_init_locked(port);
        uint32_t occupied = (~port->free_mask) & service_port_full_mask(port);
        while (occupied != 0U) {
            uint32_t i = (uint32_t)__builtin_ctz(occupied);
            occupied &= occupied - 1U;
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
            }
            if (call->payload_length <= port->payload_bytes) {
                port->payload_bytes -= call->payload_length;
            }
            if (cancelled_count < NEVA_SERVICE_CALLS_PER_PROCESS_MAX) {
                cancelled[cancelled_count++] = *call;
            }
            service_port_free_slot_locked(port, i);
        }
        spinlock_release(&port->lock);
        spinlock_irq_restore(flags);
        for (uint32_t i = 0; i < cancelled_count; i++) {
            service_release_call_resources_no_port_lock(&cancelled[i]);
            object_release(&port->base);
        }
        object_release(&port->base);
    }
}

void service_fail_dispatched_call(NevaServicePort* port,
                                  const ServiceCall* delivered,
                                  NevaStatus status) {
    ServiceCall completed = { 0 };
    uint32_t idx = service_invocation_slot(delivered->invocation_id);
    int matched = 0;
    uint64_t flags = spinlock_acquire_irqsave(&port->lock);
    if (idx < port->inflight_limit) {
        ServiceCall* call = &port->calls[idx];
        if (call->state == SERVICE_CALL_DISPATCHED
            && call->invocation_id == delivered->invocation_id) {
            completed = *call;
            matched = 1;
            if (call->asynchronous) {
                call->state = SERVICE_CALL_COMPLETED;
                call->result = (uint64_t)(int64_t)status;
            } else {
                if (call->payload_length <= port->payload_bytes) {
                    port->payload_bytes -= call->payload_length;
                }
                service_port_free_slot_locked(port, idx);
            }
            if (port->inflight_calls > 0) port->inflight_calls--;
        }
    }
    spinlock_release(&port->lock);
    spinlock_irq_restore(flags);
    if (!matched) return;
    if (!completed.asynchronous) {
        service_notify_kernel_completion(&completed, status, NULL);
        service_release_call_resources_no_port_lock(&completed);
        if (!completed.pager_delivery) {
            NevaThread* caller = service_resolve_thread(
                completed.caller_pid, completed.caller_sched_index);
            if (caller) {
                (void)service_wake_sync_caller_thread(
                    caller, (uint64_t)(int64_t)status, NEVA_INVALID_HANDLE);
                scheduler_thread_release(caller);
            }
        }
        object_release(&port->base);
        return;
    }

    NevaThread* caller = completed.pager_delivery
        ? NULL : service_resolve_thread(completed.caller_pid,
                                        completed.caller_sched_index);
    if (!caller) {
        service_cancel_calls(completed.caller_pid);
        return;
    }
    service_try_wake_async_waiter(port, caller, completed.invocation_id,
                                  completed.async_slot);
    scheduler_thread_release(caller);
}
