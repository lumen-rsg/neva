#include "service/service_internal.h"

int service_syscall_recv(TrapFrame* frame, NevaThread* server) {
    if (!frame || !server || frame->x[0] > UINT32_MAX
        || service_deadline_expired(frame->x[1])) {
        frame->x[0] = (uint64_t)(int64_t)(service_deadline_expired(frame->x[1])
            ? NEVA_STATUS_TIMED_OUT : NEVA_STATUS_INVALID_ARGUMENT);
        return 0;
    }
    NevaObject* object = process_handle_acquire_typed(
        server, (neva_handle_t)frame->x[0], HANDLE_RIGHT_READ,
        NEVA_OBJECT_SERVICE_BINDING, NULL);
    if (!object) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
        return 0;
    }
    NevaServiceBinding* binding = (NevaServiceBinding*)object;
    NevaServicePort* port = binding->port;
    ServiceCall delivered = { 0 };
    if (server->service_binding) {
        object_release(object);
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BUSY;
        return 0;
    }
    ipc_window_unmap(server);
    uint32_t server_owner_pid = thread_process_leader(server)->id;
    uint64_t flags = spinlock_acquire_irqsave(&port->lock);
    if (binding->owner_pid != server_owner_pid
        || binding->state != NEVA_SERVICE_BINDING_CURRENT
        || port->current_binding != binding
        || binding->generation != port->generation) {
        spinlock_release(&port->lock);
        spinlock_irq_restore(flags);
        object_release(object);
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_STALE;
        return 0;
    }
    uint32_t queued_index = service_queue_oldest_index(
        port->calls, sizeof(*port->calls), port->inflight_limit);
    ServiceCall* call = queued_index == SERVICE_QUEUE_INDEX_NONE
        ? NULL : &port->calls[queued_index];
    if (!call) {
        spinlock_release(&port->lock);
        spinlock_irq_restore(flags);
        uint64_t deadline = frame->x[1];
        frame->x[1] = 0;
        frame->x[2] = 0;
        frame->x[3] = 0;
        frame->x[4] = 0;
        frame->x[5] = 0;
        frame->x[6] = 0;
        frame->x[7] = 0;
        frame->x[8] = 0;
        frame->x[9] = 0;
        frame->x[10] = 0;
        frame->x[11] = 0;
        int blocked = 0;
        NevaStatus wait_status = event_wait(
            binding->receive_event, server, deadline, 0, frame, &blocked);
        object_release(object);
        if (blocked) return 1;
        frame->x[0] = (uint64_t)(int64_t)(wait_status == NEVA_STATUS_OK
            ? NEVA_STATUS_WOULD_BLOCK : wait_status);
        return 0;
    }
    call->queue_sequence = 0;
    call->state = SERVICE_CALL_DISPATCHED;
    call->binding_generation = binding->generation;
    port->queued_calls--;
    port->inflight_calls++;
    delivered = *call;
    spinlock_release(&port->lock);
    spinlock_irq_restore(flags);

    NevaThread* caller = delivered.pager_delivery
        ? NULL : scheduler_find_by_pid(delivered.caller_pid);
    if (!delivered.pager_delivery && !caller) {
        service_fail_dispatched_call(port, &delivered, NEVA_STATUS_CANCELLED);
        object_release(object);
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_CANCELLED;
        return 0;
    }
    neva_handle_t received[NEVA_SERVICE_TRANSFER_MAX] = { 0 };
    for (uint32_t i = 0; i < NEVA_SERVICE_TRANSFER_MAX; i++) {
        if (!delivered.transfer_objects[i]) continue;
        received[i] = process_handle_register(
            server, delivered.transfer_objects[i],
            delivered.transfer_rights[i] & ~HANDLE_RIGHT_TRANSFER);
        if (received[i] != NEVA_INVALID_HANDLE
            && process_handle_set_flags(server, received[i],
                                        delivered.transfer_flags[i])
                   != NEVA_STATUS_OK) {
            (void)process_handle_release(server, received[i]);
            received[i] = NEVA_INVALID_HANDLE;
        }
        if (received[i] == NEVA_INVALID_HANDLE) {
            for (uint32_t j = 0; j < i; j++) {
                if (received[j] != NEVA_INVALID_HANDLE) {
                    (void)process_handle_release(server, received[j]);
                }
            }
            if (caller) scheduler_thread_release(caller);
            service_fail_dispatched_call(port, &delivered, NEVA_STATUS_NO_MEMORY);
            object_release(object);
            frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
            return 0;
        }
    }
    if (delivered.pager_delivery) {
        NevaPagerFaultV1* fault = delivered.payload_paddr
            ? physical_to_kernel(delivered.payload_paddr) : NULL;
        if (!service_pager_fault_record_valid(fault)
            || delivered.payload_length != sizeof(*fault)
            || ((fault->request == PAGER_REQUEST_PAGE_IN
                 || fault->request == PAGER_REQUEST_WRITEBACK)
                && received[0] == NEVA_INVALID_HANDLE)
            || (fault->request != PAGER_REQUEST_PAGE_IN
                && fault->request != PAGER_REQUEST_WRITEBACK
                && received[0] != NEVA_INVALID_HANDLE)) {
            for (uint32_t i = 0; i < NEVA_SERVICE_TRANSFER_MAX; i++) {
                if (received[i] != NEVA_INVALID_HANDLE) {
                    (void)process_handle_release(server, received[i]);
                }
            }
            if (caller) scheduler_thread_release(caller);
            service_fail_dispatched_call(port, &delivered, NEVA_STATUS_BAD_STATE);
            object_release(object);
            frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_STATE;
            return 0;
        }
        if (fault->request == PAGER_REQUEST_PAGE_IN
            || fault->request == PAGER_REQUEST_WRITEBACK) {
            fault->frame_handle = received[0];
        }
    }
    uintptr_t window_va = USER_IPCBUF_BASE;
    if (delivered.payload_paddr
        && ipc_window_map_at(server, delivered.payload_paddr,
                             delivered.payload_length, &window_va) < 0) {
        for (uint32_t i = 0; i < NEVA_SERVICE_TRANSFER_MAX; i++) {
            if (received[i] != NEVA_INVALID_HANDLE) {
                (void)process_handle_release(server, received[i]);
            }
        }
        if (caller) scheduler_thread_release(caller);
        service_fail_dispatched_call(port, &delivered, NEVA_STATUS_NO_MEMORY);
        object_release(object);
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
        return 0;
    }
    int committed = 0;
    flags = spinlock_acquire_irqsave(&port->lock);
    if (binding == port->current_binding
        && binding->state == NEVA_SERVICE_BINDING_CURRENT) {
        for (uint32_t i = 0; i < port->inflight_limit; i++) {
            call = &port->calls[i];
            if (call->state != SERVICE_CALL_DISPATCHED
                || call->invocation_id != delivered.invocation_id) {
                continue;
            }
            server->service_binding = binding;
            server->service_invocation_id = delivered.invocation_id;
            server->service_pager_id = delivered.pager_delivery
                ? delivered.object_id : 0;
            for (uint32_t j = 0; j < NEVA_SERVICE_TRANSFER_MAX; j++) {
                if ((delivered.durable_transfer_mask & (1U << j)) != 0) {
                    server->service_durable_handles[j] = received[j];
                } else {
                    server->service_borrowed_handles[j] = received[j];
                }
            }
            committed = 1;
            break;
        }
    }
    spinlock_release(&port->lock);
    spinlock_irq_restore(flags);
    if (!committed) {
        ipc_window_unmap(server);
        for (uint32_t i = 0; i < NEVA_SERVICE_TRANSFER_MAX; i++) {
            if (received[i] != NEVA_INVALID_HANDLE) {
                (void)process_handle_release(server, received[i]);
            }
        }
        if (caller) scheduler_thread_release(caller);
        object_release(object);
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_CANCELLED;
        return 0;
    }
    if (caller) scheduler_thread_release(caller);
    frame->x[0] = NEVA_STATUS_OK;
    frame->x[1] = delivered.invocation_id;
    frame->x[2] = delivered.method;
    frame->x[3] = delivered.payload_length ? window_va : delivered.arg0;
    frame->x[4] = delivered.arg1;
    frame->x[5] = delivered.payload_length;
    frame->x[6] = received[0];
    frame->x[7] = delivered.caller_pid;
    frame->x[8] = received[1];
    frame->x[9] = delivered.interface_id;
    frame->x[10] = delivered.object_id;
    frame->x[11] = delivered.remote_object_type;
    frame->x[12] = ((uint64_t)delivered.caller_euid << 16)
        | (uint64_t)delivered.caller_egid;
    object_release(object);
    return 0;
}
