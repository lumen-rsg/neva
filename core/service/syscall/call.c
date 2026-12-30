#include "service/service_internal.h"

int service_syscall_call(TrapFrame* frame, NevaThread* caller, int asynchronous,
                         int paired_transfer) {
    if (!frame || !caller || frame->x[0] > UINT32_MAX
        || frame->x[4] > UINT32_MAX
        || frame->x[1] == 0 || frame->x[1] > 32
        || frame->x[5] > NEVA_SERVICE_PAYLOAD_MAX
        || (paired_transfer && (frame->x[7] == 0 || frame->x[7] > UINT32_MAX
                                || frame->x[7] == frame->x[4]))
        || service_deadline_expired(frame->x[6])) {
        frame->x[0] = (uint64_t)(int64_t)(service_deadline_expired(frame->x[6])
            ? NEVA_STATUS_TIMED_OUT : NEVA_STATUS_INVALID_ARGUMENT);
        return 0;
    }
    NevaObject* object = process_handle_acquire(
        caller, (neva_handle_t)frame->x[0], HANDLE_RIGHT_WRITE, NULL);
    if (!object || !service_remote_type_valid(object->type)) {
        object_release(object);
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
        return 0;
    }
    NevaRemoteObject* remote = (NevaRemoteObject*)object;
    if (!service_remote_type_matches_interface(remote->base.type,
                                               remote->interface_id)) {
        object_release(object);
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
        return 0;
    }
    if ((remote->method_rights & (1U << (frame->x[1] - 1U))) == 0
        || (asynchronous
            && (remote->flags & NEVA_REMOTE_FLAG_ALLOW_ASYNC) == 0)) {
        object_release(object);
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_ACCESS_DENIED;
        return 0;
    }

    neva_handle_t transfers[NEVA_SERVICE_TRANSFER_MAX] = {
        (neva_handle_t)frame->x[4],
        paired_transfer ? (neva_handle_t)frame->x[7] : NEVA_INVALID_HANDLE,
    };
    uint32_t transfer_rights[NEVA_SERVICE_TRANSFER_MAX] = { 0 };
    uint32_t transfer_flags[NEVA_SERVICE_TRANSFER_MAX] = { 0 };
    NevaObject* transfer_objects[NEVA_SERVICE_TRANSFER_MAX] = { 0 };
    for (uint32_t i = 0; i < NEVA_SERVICE_TRANSFER_MAX; i++) {
        if (transfers[i] == NEVA_INVALID_HANDLE) continue;
        transfer_objects[i] = process_handle_acquire(
            caller, transfers[i], HANDLE_RIGHT_TRANSFER, &transfer_rights[i]);
        if (!transfer_objects[i]
            || process_handle_get_flags(caller, transfers[i],
                                        &transfer_flags[i]) != NEVA_STATUS_OK) {
            for (uint32_t j = 0; j <= i; j++) {
                object_release(transfer_objects[j]);
            }
            object_release(object);
            frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
            return 0;
        }
    }
    uint32_t payload_length = (uint32_t)frame->x[5];
    uintptr_t payload = 0;
    uint8_t payload_writable = 0;
    if (payload_length > 0) {
        payload = ipc_buffer_allocate();
        if (!payload
            || copy_from_user(caller->address_space, physical_to_kernel(payload),
                              (uintptr_t)frame->x[2], payload_length) < 0) {
            ipc_buffer_release(payload);
            for (uint32_t i = 0; i < NEVA_SERVICE_TRANSFER_MAX; i++) {
                object_release(transfer_objects[i]);
            }
            object_release(object);
            frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_FAULT;
            return 0;
        }
        payload_writable = (uint8_t)(user_range_accessible(
            caller->address_space, (uintptr_t)frame->x[2],
            payload_length, 1) != 0);
    }
    if (paired_transfer
        && !service_pair_payload_valid(payload, payload_length,
                                       transfers[0], transfers[1])) {
        ipc_buffer_release(payload);
        for (uint32_t i = 0; i < NEVA_SERVICE_TRANSFER_MAX; i++) {
            object_release(transfer_objects[i]);
        }
        object_release(object);
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        return 0;
    }
    NevaServicePort* port = remote->port;
    uint64_t registry_flags = spinlock_acquire_irqsave(&g_port_registry_lock);
    if (payload_length > NEVA_SERVICE_GLOBAL_PAYLOAD_MAX
                           - g_service_payload_bytes) {
        spinlock_release(&g_port_registry_lock);
        spinlock_irq_restore(registry_flags);
        ipc_buffer_release(payload);
        for (uint32_t i = 0; i < NEVA_SERVICE_TRANSFER_MAX; i++) {
            object_release(transfer_objects[i]);
        }
        object_release(object);
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_LIMIT_REACHED;
        return 0;
    }
    g_service_payload_bytes += payload_length;
    spinlock_release(&g_port_registry_lock);
    spinlock_irq_restore(registry_flags);

    if (!asynchronous) {
        uint64_t ipc_flags = ipc_rendezvous_lock();
        caller->kernel_sp = (uint64_t)frame;
        caller->ipc_peer = 0;
        caller->ipc_state = IPC_CALLING;
        scheduler_block_thread_until(caller, BLOCK_REASON_IPC_CALL,
                                     frame->x[6]);
        ipc_rendezvous_unlock(ipc_flags);
    }
    NevaThread* caller_leader = thread_process_leader(caller);
    uint32_t exec_gen = caller_leader && caller_leader->service_process
        ? __atomic_load_n(&caller_leader->service_process->exec_generation,
                          __ATOMIC_ACQUIRE)
        : 0U;
    NevaStatus status = NEVA_STATUS_OK;
    int activation = 0;
    NevaEvent* receive_event = NULL;
    uint8_t async_slot = 0;
    int async_slot_reserved = 0;
    uint64_t reserved_invocation = 0;
    if (asynchronous) {
        uint64_t ipc_flags = ipc_rendezvous_lock();
        async_slot = NEVA_SERVICE_CALLS_PER_PROCESS_MAX;
        for (uint8_t s = 0; s < NEVA_SERVICE_CALLS_PER_PROCESS_MAX; s++) {
            if (!caller->service_async_ports[s]) {
                async_slot = s;
                caller->service_async_ports[s] = object_acquire(&port->base);
                caller->service_async_invocations[s] = 0;
                async_slot_reserved = 1;
                break;
            }
        }
        ipc_rendezvous_unlock(ipc_flags);
        if (!async_slot_reserved) {
            status = NEVA_STATUS_LIMIT_REACHED;
        }
    }
    uint64_t flags = spinlock_acquire_irqsave(&port->lock);
    uint32_t caller_calls = 0;
    for (uint32_t i = 0; i < port->inflight_limit; i++) {
        if (port->calls[i].state != SERVICE_CALL_FREE
            && port->calls[i].caller_pid == caller->id) {
            caller_calls++;
        }
    }
    if (status != NEVA_STATUS_OK) {
        // Keep pre-lock async slot reservation error.
    } else if (caller_calls >= NEVA_SERVICE_CALLS_PER_PROCESS_MAX) {
        status = NEVA_STATUS_LIMIT_REACHED;
    } else if (!port->current_binding
               && (port->flags & NEVA_SERVICE_PORT_FLAG_ACTIVATABLE) == 0) {
        status = NEVA_STATUS_PEER_CLOSED;
    } else if (port->queued_calls >= port->queue_limit
               || port->queued_calls + port->inflight_calls
                      >= port->inflight_limit
               || payload_length > NEVA_SERVICE_PORT_PAYLOAD_MAX
                                       - port->payload_bytes) {
        status = NEVA_STATUS_LIMIT_REACHED;
    }
    ServiceCall* call = NULL;
    if (status == NEVA_STATUS_OK) {
        for (uint32_t i = 0; i < port->inflight_limit; i++) {
            if (port->calls[i].state == SERVICE_CALL_FREE) {
                call = &port->calls[i];
                break;
            }
        }
        if (!call) status = NEVA_STATUS_LIMIT_REACHED;
    }
    if (status == NEVA_STATUS_OK && port->next_queue_sequence == 0) {
        status = NEVA_STATUS_LIMIT_REACHED;
    }
    if (status == NEVA_STATUS_OK) {
        object_acquire(&port->base); // Queue ownership.
        uint64_t invocation = port->next_invocation++;
        if (invocation == 0) invocation = port->next_invocation++;
        reserved_invocation = ((uint64_t)port->generation << 32)
            | (uint32_t)invocation;
        *call = (ServiceCall){
            .queue_sequence = port->next_queue_sequence++,
            .state = SERVICE_CALL_QUEUED,
            .asynchronous = (uint8_t)asynchronous,
            .async_slot = async_slot,
            .payload_writable = payload_writable,
            .caller_pid = caller->id,
            .caller_exec_generation = exec_gen,
            .caller_address_space = caller->address_space,
            .caller_euid = caller->euid,
            .caller_egid = caller->egid,
            .method = (uint32_t)frame->x[1],
            .remote_object_type = remote->base.type,
            .invocation_id = reserved_invocation,
            .interface_id = remote->interface_id,
            .object_id = remote->object_id,
            .arg0 = frame->x[2],
            .arg1 = frame->x[3],
            .transfer_objects = {
                transfer_objects[0], transfer_objects[1],
            },
            .transfer_rights = {
                transfer_rights[0], transfer_rights[1],
            },
            .transfer_flags = {
                transfer_flags[0], transfer_flags[1],
            },
            .payload_paddr = payload,
            .payload_user_vaddr = (uintptr_t)frame->x[2],
            .payload_length = payload_length,
        };
        port->queued_calls++;
        port->payload_bytes += payload_length;
        activation = !port->current_binding;
        if (port->current_binding && port->current_binding->receive_event) {
            receive_event = (NevaEvent*)object_acquire(
                &port->current_binding->receive_event->base);
        }
    }
    spinlock_release(&port->lock);
    spinlock_irq_restore(flags);
    if (async_slot_reserved) {
        NevaServicePort* dropped_slot_port = NULL;
        uint64_t ipc_flags = ipc_rendezvous_lock();
        if (status == NEVA_STATUS_OK) {
            if (caller->service_async_ports[async_slot] == port) {
                caller->service_async_invocations[async_slot] =
                    reserved_invocation;
            }
        } else if (caller->service_async_ports[async_slot] == port) {
            dropped_slot_port =
                (NevaServicePort*)caller->service_async_ports[async_slot];
            caller->service_async_ports[async_slot] = NULL;
            caller->service_async_invocations[async_slot] = 0;
        }
        ipc_rendezvous_unlock(ipc_flags);
        if (dropped_slot_port) object_release(&dropped_slot_port->base);
    }
    object_release(object);
    if (status != NEVA_STATUS_OK) {
        if (!asynchronous) {
            uint64_t ipc_flags = ipc_rendezvous_lock();
            caller->ipc_state = IPC_NONE;
            scheduler_cancel_current_block(caller);
            ipc_rendezvous_unlock(ipc_flags);
        }
        for (uint32_t i = 0; i < NEVA_SERVICE_TRANSFER_MAX; i++) {
            object_release(transfer_objects[i]);
        }
        service_release_payload(port, payload, payload_length);
        frame->x[0] = (uint64_t)(int64_t)status;
        return 0;
    }
    for (uint32_t i = 0; i < NEVA_SERVICE_TRANSFER_MAX; i++) {
        if (transfers[i] == NEVA_INVALID_HANDLE) continue;
        // Admission, not server receive, is the ownership boundary. The call's
        // pinned object reference now carries the capability until completion.
        (void)process_handle_release(caller, transfers[i]);
    }
    if (activation && port->activation_event) {
        (void)event_signal(port->activation_event, 1);
    }
    if (receive_event) {
        (void)event_signal(receive_event, 1);
        object_release(&receive_event->base);
    }
    if (asynchronous) {
        frame->x[0] = async_slot;
        return 0;
    }
    return scheduler_commit_current_block(caller);
}
