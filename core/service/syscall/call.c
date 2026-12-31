#include "service/service_internal.h"
#include "fault_access.h"

typedef struct {
    neva_handle_t handles[NEVA_SERVICE_TRANSFER_MAX];
    NevaObject* objects[NEVA_SERVICE_TRANSFER_MAX];
    uint32_t rights[NEVA_SERVICE_TRANSFER_MAX];
    uint32_t flags[NEVA_SERVICE_TRANSFER_MAX];
} ServiceCallTransfers;

__attribute__((noinline))
static int service_call_acquire_transfers(NevaThread* caller,
                                          neva_handle_t h0, neva_handle_t h1,
                                          ServiceCallTransfers* out) {
    out->handles[0] = h0;
    out->handles[1] = h1;
    out->objects[0] = NULL;
    out->objects[1] = NULL;
    out->rights[0] = 0;
    out->rights[1] = 0;
    out->flags[0] = 0;
    out->flags[1] = 0;

    for (uint32_t i = 0; i < NEVA_SERVICE_TRANSFER_MAX; i++) {
        if (out->handles[i] == NEVA_INVALID_HANDLE) continue;
        out->objects[i] = process_handle_acquire_with_flags(
            caller, out->handles[i], HANDLE_RIGHT_TRANSFER,
            &out->rights[i], &out->flags[i]);
        if (!out->objects[i]) {
            for (uint32_t j = 0; j < i; j++) {
                object_release(out->objects[j]);
                out->objects[j] = NULL;
            }
            return -1;
        }
    }
    return 0;
}

__attribute__((noinline))
static void service_call_release_transfers(ServiceCallTransfers* xfer) {
    for (uint32_t i = 0; i < NEVA_SERVICE_TRANSFER_MAX; i++) {
        if (xfer->objects[i]) {
            object_release(xfer->objects[i]);
            xfer->objects[i] = NULL;
        }
    }
}

__attribute__((noinline))
static void service_call_release_caller_handles(NevaThread* caller,
                                                const ServiceCallTransfers* xfer) {
    for (uint32_t i = 0; i < NEVA_SERVICE_TRANSFER_MAX; i++) {
        if (xfer->handles[i] == NEVA_INVALID_HANDLE) continue;
        // Admission, not server receive, is the ownership boundary. The call's
        // pinned object reference now carries the capability until completion.
        (void)process_handle_release(caller, xfer->handles[i]);
    }
}

__attribute__((noinline))
static int service_copy_payload_from_user_slow(AddressSpace* as,
                                               uintptr_t payload,
                                               uintptr_t user_src,
                                               uint32_t length,
                                               uint8_t* writable_out) {
    if (copy_from_user(as, physical_to_kernel(payload), user_src, length) < 0) {
        return -1;
    }
    *writable_out = (uint8_t)(user_range_accessible(as, user_src, length, 1) != 0);
    return 0;
}

static int service_copy_payload_from_user(AddressSpace* as, uintptr_t user_src,
                                          uint32_t length, uintptr_t* paddr_out,
                                          uint8_t* writable_out) {
    uintptr_t payload = ipc_bounce_allocate();
    if (!payload) return -1;

#if defined(__STDC_HOSTED__) && __STDC_HOSTED__ == 0
    if (as && user_src <= MMU_USER_VA_TOP
        && (user_src + length - 1U) >= user_src
        && (user_src + length - 1U) <= MMU_USER_VA_TOP
        && length <= (MMU_PAGE_SIZE - (user_src & (MMU_PAGE_SIZE - 1U)))) {
        // Single-page fast path: pin & lock VM once, check writable PTE first
        // to avoid the second 9-lock user_range_accessible(..., 1) walk.
        if (vm_address_pin(&as->vm) == NEVA_STATUS_OK) {
            uint64_t irq = vm_address_lock(&as->vm);
            const VmArea* area = vm_area_find(&as->vm.areas, user_src);
            uintptr_t paddr = 0;
            uintptr_t page_pa = 0;
            int pinned = 0;
            int write_known = 0;
            uint8_t writable = 0;
            if (area && area->kind != VM_AREA_GUARD
                && area->kind != VM_AREA_DEVICE) {
                if (mmu_translate_user(as, user_src, 1, &paddr) == 0) {
                    writable = 1;
                    write_known = 1;
                } else if (mmu_translate_user(as, user_src, 0, &paddr) == 0) {
                    if ((area->prot & VM_PROT_WRITE) == 0U) {
                        writable = 0;
                        write_known = 1;
                    }
                } else {
                    paddr = 0;
                }
                if (paddr != 0U) {
                    page_pa = paddr & ~((uintptr_t)MMU_PAGE_SIZE - 1U);
                    if (pmm_frame_kind(page_pa) != PMM_FRAME_DEVICE
                        && pmm_frame_pin(page_pa) == 0) {
                        pinned = 1;
                    }
                }
            }
            vm_address_unlock(&as->vm, irq);
            vm_address_unpin(&as->vm);
            if (pinned) {
                int rc = fault_access_copy(physical_to_kernel(payload),
                                           physical_to_kernel(paddr), length);
                (void)pmm_frame_unpin(page_pa);
                if (rc == 0) {
                    if (!write_known) {
                        writable = (uint8_t)(user_range_accessible(
                            as, user_src, length, 1) != 0);
                    }
                    *paddr_out = payload;
                    *writable_out = writable;
                    return 0;
                }
                ipc_bounce_release(payload);
                return -1;
            }
        }
    }
#endif

    if (service_copy_payload_from_user_slow(as, payload, user_src, length,
                                            writable_out) < 0) {
        ipc_bounce_release(payload);
        return -1;
    }
    *paddr_out = payload;
    return 0;
}

__attribute__((noinline))
static int service_call_reserve_async_slot(NevaThread* caller,
                                           NevaServicePort* port,
                                           uint8_t* slot_out) {
    uint64_t ipc_flags = ipc_rendezvous_lock();
    uint8_t async_slot = NEVA_SERVICE_CALLS_PER_PROCESS_MAX;
    int reserved = 0;
    for (uint8_t s = 0; s < NEVA_SERVICE_CALLS_PER_PROCESS_MAX; s++) {
        if (!caller->service_async_ports[s]) {
            async_slot = s;
            caller->service_async_ports[s] = object_acquire(&port->base);
            caller->service_async_invocations[s] = 0;
            reserved = 1;
            break;
        }
    }
    ipc_rendezvous_unlock(ipc_flags);
    *slot_out = async_slot;
    return reserved;
}

__attribute__((noinline))
static void service_call_finalize_async_slot(NevaThread* caller,
                                             NevaServicePort* port,
                                             uint8_t async_slot,
                                             NevaStatus status,
                                             uint64_t invocation) {
    NevaServicePort* dropped_slot_port = NULL;
    uint64_t ipc_flags = ipc_rendezvous_lock();
    if (status == NEVA_STATUS_OK) {
        if (caller->service_async_ports[async_slot] == port) {
            caller->service_async_invocations[async_slot] = invocation;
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

__attribute__((noinline))
static void service_call_abort_sync_block(NevaThread* caller) {
    uint64_t ipc_flags = ipc_rendezvous_lock();
    caller->ipc_state = IPC_NONE;
    __atomic_store_n(&caller->ipc_reply_staged, 0U, __ATOMIC_RELEASE);
    scheduler_cancel_current_block(caller);
    ipc_rendezvous_unlock(ipc_flags);
}

__attribute__((noinline))
static uint32_t service_port_count_caller_calls_locked(
    const NevaServicePort* port, uint32_t caller_pid) {
    uint32_t count = 0;
    uint32_t occupied = (~port->free_mask) & service_port_full_mask(port);
    while (occupied != 0U) {
        uint32_t i = (uint32_t)__builtin_ctz(occupied);
        occupied &= occupied - 1U;
        if (port->calls[i].state != SERVICE_CALL_FREE
            && port->calls[i].caller_pid == caller_pid) {
            count++;
        }
    }
    return count;
}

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

    neva_handle_t h0 = (neva_handle_t)frame->x[4];
    neva_handle_t h1 = paired_transfer
        ? (neva_handle_t)frame->x[7] : NEVA_INVALID_HANDLE;
    int has_transfers = (h0 != NEVA_INVALID_HANDLE || h1 != NEVA_INVALID_HANDLE);
    ServiceCallTransfers xfer;
    if (has_transfers) {
        if (service_call_acquire_transfers(caller, h0, h1, &xfer) < 0) {
            object_release(object);
            frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
            return 0;
        }
    } else {
        xfer.handles[0] = NEVA_INVALID_HANDLE;
        xfer.handles[1] = NEVA_INVALID_HANDLE;
        xfer.objects[0] = NULL;
        xfer.objects[1] = NULL;
        xfer.rights[0] = 0;
        xfer.rights[1] = 0;
        xfer.flags[0] = 0;
        xfer.flags[1] = 0;
    }

    uint32_t payload_length = (uint32_t)frame->x[5];
    uintptr_t payload = 0;
    uint8_t payload_writable = 0;
    if (payload_length > 0U) {
        if (service_copy_payload_from_user(caller->address_space,
                                           (uintptr_t)frame->x[2],
                                           payload_length, &payload,
                                           &payload_writable) < 0) {
            if (has_transfers) service_call_release_transfers(&xfer);
            object_release(object);
            frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_FAULT;
            return 0;
        }
    }
    if (paired_transfer
        && !service_pair_payload_valid(payload, payload_length, h0, h1)) {
        ipc_bounce_release(payload);
        if (has_transfers) service_call_release_transfers(&xfer);
        object_release(object);
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        return 0;
    }

    NevaServicePort* port = remote->port;
    if (payload_length > 0U
        && service_global_payload_reserve(payload_length) < 0) {
        ipc_bounce_release(payload);
        if (has_transfers) service_call_release_transfers(&xfer);
        object_release(object);
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_LIMIT_REACHED;
        return 0;
    }

    if (!asynchronous) {
        uint64_t ipc_flags = ipc_rendezvous_lock();
        caller->kernel_sp = (uint64_t)frame;
        caller->ipc_peer = 0;
        caller->ipc_state = IPC_CALLING;
        __atomic_store_n(&caller->ipc_reply_staged, 0U, __ATOMIC_RELEASE);
        scheduler_block_thread_until(caller, BLOCK_REASON_IPC_CALL,
                                     frame->x[6]);
        ipc_rendezvous_unlock(ipc_flags);
    }

    NevaThread* caller_leader = thread_process_leader(caller);
    uint32_t caller_tgid = caller_leader
        ? (caller_leader->tgid != 0U ? caller_leader->tgid : caller_leader->id)
        : caller->id;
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
        async_slot_reserved = service_call_reserve_async_slot(
            caller, port, &async_slot);
        if (!async_slot_reserved) status = NEVA_STATUS_LIMIT_REACHED;
    }

    uint64_t flags = spinlock_acquire_irqsave(&port->lock);
    service_port_ensure_init_locked(port);
    if (status == NEVA_STATUS_OK) {
        uint32_t total_active =
            (uint32_t)port->queued_calls + (uint32_t)port->inflight_calls;
        if (total_active >= NEVA_SERVICE_CALLS_PER_PROCESS_MAX
            && service_port_count_caller_calls_locked(port, caller->id)
                   >= NEVA_SERVICE_CALLS_PER_PROCESS_MAX) {
            status = NEVA_STATUS_LIMIT_REACHED;
        } else if (!port->current_binding
                   && (port->flags & NEVA_SERVICE_PORT_FLAG_ACTIVATABLE) == 0) {
            status = NEVA_STATUS_PEER_CLOSED;
        } else if (port->queued_calls >= port->queue_limit
                   || total_active >= port->inflight_limit
                   || payload_length > NEVA_SERVICE_PORT_PAYLOAD_MAX
                                           - port->payload_bytes
                   || port->next_queue_sequence == 0) {
            status = NEVA_STATUS_LIMIT_REACHED;
        }
    }
    uint32_t slot = SERVICE_QUEUE_INDEX_NONE;
    if (status == NEVA_STATUS_OK) {
        slot = service_port_alloc_slot_locked(port);
        if (slot == SERVICE_QUEUE_INDEX_NONE) status = NEVA_STATUS_LIMIT_REACHED;
    }
    if (status == NEVA_STATUS_OK) {
        object_acquire(&port->base); // Queue ownership.
        reserved_invocation = service_make_invocation_id(
            port->generation, &port->next_invocation, slot);
        // Populate in-place to avoid a ~200B compound-literal stack frame (NV-C12).
        ServiceCall* call = &port->calls[slot];
        call->queue_sequence = port->next_queue_sequence++;
        call->state = SERVICE_CALL_QUEUED;
        call->asynchronous = (uint8_t)asynchronous;
        call->async_slot = async_slot;
        call->pager_delivery = 0;
        call->durable_transfer_mask = 0;
        call->payload_writable = payload_writable;
        call->caller_pid = caller->id;
        call->caller_tgid = caller_tgid;
        call->caller_sched_index = caller->sched_index;
        call->caller_exec_generation = exec_gen;
        call->caller_address_space = caller->address_space;
        NevaCredSnapshot caller_cred = thread_cred_snapshot(caller_leader);
        call->caller_euid = caller_cred.euid;
        call->caller_egid = caller_cred.egid;
        call->binding_generation = 0;
        call->method = (uint32_t)frame->x[1];
        call->remote_object_type = remote->base.type;
        call->invocation_id = reserved_invocation;
        call->interface_id = remote->interface_id;
        call->object_id = remote->object_id;
        call->arg0 = frame->x[2];
        call->arg1 = frame->x[3];
        call->transfer_objects[0] = xfer.objects[0];
        call->transfer_objects[1] = xfer.objects[1];
        call->transfer_rights[0] = xfer.rights[0];
        call->transfer_rights[1] = xfer.rights[1];
        call->transfer_flags[0] = xfer.flags[0];
        call->transfer_flags[1] = xfer.flags[1];
        call->payload_paddr = payload;
        call->payload_user_vaddr = (uintptr_t)frame->x[2];
        call->payload_length = payload_length;
        call->result = 0;
        call->pager_cookie = 0;
        call->reply_handle = NEVA_INVALID_HANDLE;
        call->kernel_completion = NULL;
        call->kernel_context = NULL;

        service_port_enqueue_slot_locked(port, slot);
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
        service_call_finalize_async_slot(
            caller, port, async_slot, status, reserved_invocation);
    }
    object_release(object);
    if (status != NEVA_STATUS_OK) {
        if (!asynchronous) service_call_abort_sync_block(caller);
        if (has_transfers) service_call_release_transfers(&xfer);
        if (payload) ipc_bounce_release(payload);
        if (payload_length > 0U) service_global_payload_release(payload_length);
        frame->x[0] = (uint64_t)(int64_t)status;
        return 0;
    }
    if (has_transfers) service_call_release_caller_handles(caller, &xfer);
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
