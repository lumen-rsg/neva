#include "service/service_internal.h"

__attribute__((noinline))
static void service_recv_release_handles(NevaThread* server,
                                         const neva_handle_t* handles,
                                         uint32_t count) {
    for (uint32_t i = 0; i < count; i++) {
        if (handles[i] != NEVA_INVALID_HANDLE) {
            (void)process_handle_release(server, handles[i]);
        }
    }
}

__attribute__((noinline))
static int service_recv_register_transfers(NevaThread* server,
                                           const ServiceCall* delivered,
                                           neva_handle_t* received) {
    for (uint32_t i = 0; i < NEVA_SERVICE_TRANSFER_MAX; i++) {
        if (!delivered->transfer_objects[i]) continue;
        received[i] = process_handle_register_with_flags(
            server, delivered->transfer_objects[i],
            delivered->transfer_rights[i] & ~HANDLE_RIGHT_TRANSFER,
            delivered->transfer_flags[i]);
        if (received[i] == NEVA_INVALID_HANDLE) {
            service_recv_release_handles(server, received, i);
            return -1;
        }
    }
    return 0;
}

__attribute__((noinline))
static int service_recv_prepare_pager(const ServiceCall* delivered,
                                      uintptr_t bounce_pa,
                                      const neva_handle_t* received) {
    NevaPagerFaultV1* fault = bounce_pa
        ? (NevaPagerFaultV1*)physical_to_kernel(bounce_pa) : NULL;
    if (!service_pager_fault_record_valid(fault)
        || delivered->payload_length != sizeof(*fault)
        || ((fault->request == PAGER_REQUEST_PAGE_IN
             || fault->request == PAGER_REQUEST_WRITEBACK)
            && received[0] == NEVA_INVALID_HANDLE)
        || (fault->request != PAGER_REQUEST_PAGE_IN
            && fault->request != PAGER_REQUEST_WRITEBACK
            && received[0] != NEVA_INVALID_HANDLE)) {
        return -1;
    }
    if (fault->request == PAGER_REQUEST_PAGE_IN
        || fault->request == PAGER_REQUEST_WRITEBACK) {
        fault->frame_handle = received[0];
    }
    return 0;
}

// Attempts to dequeue and commit one queued ServiceCall from `binding` into
// `frame`. Returns:
//   1  -> call delivered (frame->x[0..12] populated)
//   0  -> queue empty (frame untouched)
//  -1  -> terminal error (frame->x[0] populated with error status)
static int service_recv_dequeue_one(TrapFrame* frame, NevaThread* server,
                                    NevaServiceBinding* binding) {
    NevaServicePort* port = binding->port;
    ServiceCall delivered = { 0 };
    if (server->service_binding) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BUSY;
        return -1;
    }
    ipc_window_release_nonpersistent(server);
    uint32_t server_owner_pid = thread_process_leader(server)->id;
    uintptr_t bounce_pa = 0;

    uint64_t flags = spinlock_acquire_irqsave(&port->lock);
    if (binding->owner_pid != server_owner_pid
        || binding->state != NEVA_SERVICE_BINDING_CURRENT
        || port->current_binding != binding
        || binding->generation != port->generation) {
        spinlock_release(&port->lock);
        spinlock_irq_restore(flags);
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_STALE;
        return -1;
    }
    uint32_t queued_index = service_port_dequeue_slot_locked(port);
    if (queued_index == SERVICE_QUEUE_INDEX_NONE) {
        spinlock_release(&port->lock);
        spinlock_irq_restore(flags);
        return 0;
    }
    ServiceCall* call = &port->calls[queued_index];
    bounce_pa = call->payload_paddr;
    call->queue_sequence = 0;
    call->state = SERVICE_CALL_DISPATCHED;
    call->binding_generation = binding->generation;
    // Transfer exclusive ownership of the temporary bounce page to this recv
    // path so concurrent cancellation cannot free it while we copy into the
    // server's persistent receive window.
    call->payload_paddr = 0;
    port->queued_calls--;
    port->inflight_calls++;
    delivered = *call;
    spinlock_release(&port->lock);
    spinlock_irq_restore(flags);

    neva_handle_t received[NEVA_SERVICE_TRANSFER_MAX] = { 0 };
    if (delivered.transfer_objects[0] || delivered.transfer_objects[1]) {
        if (service_recv_register_transfers(server, &delivered, received) < 0) {
            if (bounce_pa) ipc_bounce_release(bounce_pa);
            service_fail_dispatched_call(port, &delivered, NEVA_STATUS_NO_MEMORY);
            frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
            return -1;
        }
    }
    if (delivered.pager_delivery
        && service_recv_prepare_pager(&delivered, bounce_pa, received) < 0) {
        if (bounce_pa) ipc_bounce_release(bounce_pa);
        service_recv_release_handles(server, received, NEVA_SERVICE_TRANSFER_MAX);
        service_fail_dispatched_call(port, &delivered, NEVA_STATUS_BAD_STATE);
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_STATE;
        return -1;
    }

    uintptr_t window_va = USER_IPCBUF_BASE;
    if (bounce_pa != 0U) {
        int delivered_ok = ipc_window_deliver_payload(
            server, physical_to_kernel(bounce_pa),
            delivered.payload_length, &window_va);
        ipc_bounce_release(bounce_pa);
        bounce_pa = 0;
        if (delivered_ok < 0) {
            service_recv_release_handles(
                server, received, NEVA_SERVICE_TRANSFER_MAX);
            service_fail_dispatched_call(
                port, &delivered, NEVA_STATUS_NO_MEMORY);
            frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
            return -1;
        }
    }

    int committed = 0;
    flags = spinlock_acquire_irqsave(&port->lock);
    if (binding == port->current_binding
        && binding->state == NEVA_SERVICE_BINDING_CURRENT) {
        call = &port->calls[queued_index];
        if (call->state == SERVICE_CALL_DISPATCHED
            && call->invocation_id == delivered.invocation_id) {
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
        }
    }
    spinlock_release(&port->lock);
    spinlock_irq_restore(flags);
    if (!committed) {
        ipc_window_clear_active_len(server);
        service_recv_release_handles(server, received, NEVA_SERVICE_TRANSFER_MAX);
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_CANCELLED;
        return -1;
    }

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
    frame->x[12] = ((uint64_t)delivered.caller_tgid << NEVA_SERVICE_META_TGID_SHIFT)
        | ((uint64_t)delivered.caller_euid << NEVA_SERVICE_META_EUID_SHIFT)
        | (uint64_t)delivered.caller_egid;
    return 1;
}

void service_syscall_recv_resume(TrapFrame* frame, NevaThread* server) {
    if (!frame || !server) return;
    neva_handle_t binding_handle = server->service_recv_resume_handle;
    server->service_recv_resume_handle = NEVA_INVALID_HANDLE;
    if (binding_handle == NEVA_INVALID_HANDLE
        || (NevaStatus)(int64_t)frame->x[0] != NEVA_STATUS_OK) {
        return;
    }
    NevaObject* object = process_handle_acquire_typed(
        server, binding_handle, HANDLE_RIGHT_READ,
        NEVA_OBJECT_SERVICE_BINDING, NULL);
    if (!object) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
        return;
    }
    // Re-check the port queue immediately upon waking from receive_event so
    // an idle recv delivers the queued call in 1 syscall instead of 2 (PERF-04).
    // If no call is queued (e.g., custom wake_event), frame->x[0]=OK and x[1]=0
    // is preserved for sys_service_recv_or_wake() callers.
    (void)service_recv_dequeue_one(frame, server, (NevaServiceBinding*)object);
    object_release(object);
}

int service_syscall_recv(TrapFrame* frame, NevaThread* server) {
    if (server) {
        server->service_recv_resume_handle = NEVA_INVALID_HANDLE;
    }
    if (!frame || !server || frame->x[0] > UINT32_MAX) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        return 0;
    }
    if (frame->x[1] != 0ULL && service_deadline_expired(frame->x[1])) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_TIMED_OUT;
        return 0;
    }
    neva_handle_t binding_handle = (neva_handle_t)frame->x[0];
    uint64_t deadline = frame->x[1];
    NevaObject* object = process_handle_acquire_typed(
        server, binding_handle, HANDLE_RIGHT_READ,
        NEVA_OBJECT_SERVICE_BINDING, NULL);
    if (!object) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
        return 0;
    }
    NevaServiceBinding* binding = (NevaServiceBinding*)object;

    for (uint32_t attempt = 0; attempt < 2U; attempt++) {
        int dq = service_recv_dequeue_one(frame, server, binding);
        if (dq != 0) {
            object_release(object);
            return 0;
        }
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
        frame->x[12] = 0;
        if (deadline == 0ULL || attempt > 0) {
            // Non-blocking poll (deadline == 0) or wake without a queued call
            // (e.g., driver custom wake_event): return WOULD_BLOCK immediately.
            object_release(object);
            frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_WOULD_BLOCK;
            return 0;
        }
        int blocked = 0;
        server->service_recv_resume_handle = binding_handle;
        NevaStatus wait_status = event_wait(
            binding->receive_event, server, deadline, 0, frame, &blocked);
        if (blocked) {
            object_release(object);
            return 1;
        }
        server->service_recv_resume_handle = NEVA_INVALID_HANDLE;
        if (wait_status == NEVA_STATUS_OK) {
            // Consumed a pending receive_event signal: re-check port queue
            // immediately inside this syscall.
            continue;
        }
        object_release(object);
        frame->x[0] = (uint64_t)(int64_t)wait_status;
        return 0;
    }
    object_release(object);
    frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_WOULD_BLOCK;
    return 0;
}
