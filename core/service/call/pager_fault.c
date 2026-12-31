#include "service/service_internal.h"

int service_pager_fault_record_valid(const NevaPagerFaultV1* fault) {
    if (!fault || fault->magic != NEVA_PAGER_FAULT_MAGIC
        || fault->version != NEVA_PAGER_ABI_VERSION
        || fault->size != sizeof(*fault)) {
        return 0;
    }
    if (fault->fault_cookie == 0 || fault->pager_id == 0
        || fault->pager_generation == 0 || fault->object_id == 0
        || fault->object_generation == 0 || fault->frame_handle != 0
        || fault->reserved0 != 0) {
        return 0;
    }
    if (fault->request == PAGER_REQUEST_PAGE_IN) {
        return fault->access == PAGER_ACCESS_READ
            || fault->access == PAGER_ACCESS_WRITE
            || fault->access == PAGER_ACCESS_EXECUTE;
    }
    return (fault->request == PAGER_REQUEST_DIRTY
            || fault->request == PAGER_REQUEST_WRITEBACK)
        && fault->access == PAGER_ACCESS_WRITE;
}

NevaStatus service_port_enqueue_pager_fault(
        NevaObject* object, uint32_t expected_generation,
        const NevaPagerFaultV1* fault, NevaObject* frame_grant,
        ServiceKernelCallCompletion completion, void* context) {
    int page_in = fault && fault->request == PAGER_REQUEST_PAGE_IN;
    int frame_delivery = fault
        && (fault->request == PAGER_REQUEST_PAGE_IN
            || fault->request == PAGER_REQUEST_WRITEBACK);
    if (!object || object->type != NEVA_OBJECT_SERVICE_PORT
        || expected_generation == 0 || !service_pager_fault_record_valid(fault)
        || (frame_delivery
            && (!frame_grant
                || frame_grant->type != NEVA_OBJECT_FRAME_GRANT))
        || (!frame_delivery && frame_grant)
        || !completion || !context) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uintptr_t payload = ipc_bounce_allocate();
    if (!payload) return NEVA_STATUS_NO_MEMORY;
    *(NevaPagerFaultV1*)physical_to_kernel(payload) = *fault;

    NevaServicePort* port = (NevaServicePort*)object;
    if (service_global_payload_reserve((uint32_t)sizeof(*fault)) < 0) {
        ipc_bounce_release(payload);
        return NEVA_STATUS_LIMIT_REACHED;
    }

    NevaStatus status = NEVA_STATUS_OK;
    NevaEvent* receive_event = NULL;
    uint64_t flags = spinlock_acquire_irqsave(&port->lock);
    NevaServiceBinding* binding = port->current_binding;
    if (!binding || binding->state != NEVA_SERVICE_BINDING_CURRENT) {
        status = NEVA_STATUS_PEER_CLOSED;
    } else if (port->generation != expected_generation
               || binding->generation != expected_generation) {
        status = NEVA_STATUS_STALE;
    } else if (port->queued_calls >= port->queue_limit
               || port->queued_calls + port->inflight_calls
                      >= port->inflight_limit
               || sizeof(*fault) > NEVA_SERVICE_PORT_PAYLOAD_MAX
                                       - port->payload_bytes) {
        status = NEVA_STATUS_LIMIT_REACHED;
    }
    if (status == NEVA_STATUS_OK && port->next_queue_sequence == 0) {
        status = NEVA_STATUS_LIMIT_REACHED;
    }
    uint32_t slot = SERVICE_QUEUE_INDEX_NONE;
    if (status == NEVA_STATUS_OK) {
        slot = service_port_alloc_slot_locked(port);
        if (slot == SERVICE_QUEUE_INDEX_NONE) status = NEVA_STATUS_LIMIT_REACHED;
    }
    if (status == NEVA_STATUS_OK) {
        object_acquire(&port->base);
        ServiceCall* call = &port->calls[slot];
        *call = (ServiceCall){
            .queue_sequence = port->next_queue_sequence++,
            .state = SERVICE_CALL_QUEUED,
            .pager_delivery = 1,
            .durable_transfer_mask = frame_delivery ? 1U : 0U,
            .caller_sched_index = -1,
            .method = fault->request,
            .remote_object_type = NEVA_OBJECT_PAGER,
            .invocation_id = service_make_invocation_id(
                port->generation, &port->next_invocation, slot),
            .interface_id = NEVA_PAGER_INTERFACE_ID,
            .object_id = fault->pager_id,
            .transfer_objects = {
                frame_delivery ? object_acquire(frame_grant) : NULL,
                NULL,
            },
            .transfer_rights = {
                HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC
                    | HANDLE_RIGHT_INSPECT,
                0,
            },
            .payload_paddr = payload,
            .payload_length = sizeof(*fault),
            .pager_cookie = page_in ? fault->fault_cookie : 0,
            .kernel_completion = completion,
            .kernel_context = context,
        };
        service_port_enqueue_slot_locked(port, slot);
        port->queued_calls++;
        port->payload_bytes += sizeof(*fault);
        if (binding->receive_event) {
            receive_event = (NevaEvent*)object_acquire(
                &binding->receive_event->base);
        }
    }
    spinlock_release(&port->lock);
    spinlock_irq_restore(flags);
    if (status != NEVA_STATUS_OK) {
        ipc_bounce_release(payload);
        service_global_payload_release((uint32_t)sizeof(*fault));
        return status;
    }
    if (receive_event) {
        (void)event_signal(receive_event, 1);
        object_release(&receive_event->base);
    }
    return NEVA_STATUS_OK;
}

NevaStatus service_port_cancel_pager_fault(NevaObject* object,
                                           uint64_t fault_cookie) {
    if (!object || object->type != NEVA_OBJECT_SERVICE_PORT
        || fault_cookie == 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaServicePort* port = (NevaServicePort*)object;
    ServiceCall cancelled = { 0 };
    uint32_t server_pid = 0;
    uint64_t flags = spinlock_acquire_irqsave(&port->lock);
    service_port_ensure_init_locked(port);
    uint32_t occupied = (~port->free_mask) & service_port_full_mask(port);
    while (occupied != 0U) {
        uint32_t i = (uint32_t)__builtin_ctz(occupied);
        occupied &= occupied - 1U;
        ServiceCall* call = &port->calls[i];
        if (!call->pager_delivery || call->pager_cookie != fault_cookie
            || (call->state != SERVICE_CALL_QUEUED
                && call->state != SERVICE_CALL_DISPATCHED)) {
            continue;
        }
        cancelled = *call;
        if (call->state == SERVICE_CALL_QUEUED && port->queued_calls > 0) {
            port->queued_calls--;
        } else if (call->state == SERVICE_CALL_DISPATCHED
                   && port->inflight_calls > 0) {
            port->inflight_calls--;
            if (port->current_binding) {
                server_pid = port->current_binding->owner_pid;
            }
        }
        if (call->payload_length <= port->payload_bytes) {
            port->payload_bytes -= call->payload_length;
        }
        service_port_free_slot_locked(port, i);
        break;
    }
    spinlock_release(&port->lock);
    spinlock_irq_restore(flags);
    if (!cancelled.invocation_id) return NEVA_STATUS_NOT_FOUND;

    NevaThread* server = server_pid ? scheduler_find_by_pid(server_pid) : NULL;
    service_notify_kernel_completion(&cancelled, NEVA_STATUS_CANCELLED, server);
    service_release_call_resources_no_port_lock(&cancelled);
    object_release(&port->base);
    if (server) scheduler_thread_release(server);
    return NEVA_STATUS_OK;
}
