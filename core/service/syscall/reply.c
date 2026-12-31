#include "service/service_internal.h"

__attribute__((noinline))
static void service_reply_handle_stale(NevaThread* server, int was_cancelled,
                                       int unmap_orphan,
                                       neva_handle_t src_reply_handle) {
    if (was_cancelled) {
        ipc_window_clear_active_len(server);
        service_abort_received_handles(server);
        // Unconditionally release the server's reply handle if the call was
        // already cancelled while dispatched to this server (VFSD-PERF-10).
        if (src_reply_handle != NEVA_INVALID_HANDLE) {
            (void)process_handle_release(server, src_reply_handle);
        }
    } else if (unmap_orphan) {
        ipc_window_release_nonpersistent(server);
    }
}

__attribute__((noinline))
static void service_reply_finish_pager(NevaServicePort* port,
                                       const ServiceCall* completed,
                                       uint64_t reply_result,
                                       NevaThread* server) {
    NevaStatus completion_status = (int64_t)reply_result <= 0
        ? (NevaStatus)(int64_t)reply_result
        : NEVA_STATUS_INVALID_ARGUMENT;
    service_notify_kernel_completion(completed, completion_status, server);
    service_release_call_resources_no_port_lock(completed);
    object_release(&port->base);
}

int service_syscall_reply(TrapFrame* frame, NevaThread* server) {
    if (!frame || !server || frame->x[0] > UINT32_MAX
        || frame->x[3] > UINT32_MAX) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        return 0;
    }
    NevaObject* object = process_handle_acquire_typed(
        server, (neva_handle_t)frame->x[0], HANDLE_RIGHT_WRITE,
        NEVA_OBJECT_SERVICE_BINDING, NULL);
    if (!object) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
        return 0;
    }
    NevaServiceBinding* binding = (NevaServiceBinding*)object;
    NevaServicePort* port = binding->port;
    uint64_t invocation = frame->x[1];
    neva_handle_t src_reply_handle = (neva_handle_t)frame->x[3];
    uint32_t idx = service_invocation_slot(invocation);
    ServiceCall completed = { 0 };

    uint64_t flags = spinlock_acquire_irqsave(&port->lock);
    ServiceCall* call = NULL;
    if (idx < port->inflight_limit
        && port->calls[idx].state == SERVICE_CALL_DISPATCHED
        && port->calls[idx].invocation_id == invocation) {
        call = &port->calls[idx];
    }
    if (!call || binding != port->current_binding
        || binding->state != NEVA_SERVICE_BINDING_CURRENT
        || binding->generation != call->binding_generation
        || server->service_binding != binding
        || server->service_invocation_id != invocation) {
        int was_cancelled = (!call && server->service_binding == binding
                             && server->service_invocation_id == invocation);
        if (was_cancelled) {
            server->service_binding = NULL;
            server->service_invocation_id = 0;
            server->service_pager_id = 0;
        }
        int unmap_orphan = (!was_cancelled && !server->service_binding
                            && server->service_invocation_id == 0);
        spinlock_release(&port->lock);
        spinlock_irq_restore(flags);
        service_reply_handle_stale(
            server, was_cancelled, unmap_orphan, src_reply_handle);
        object_release(object);
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_STALE;
        return 0;
    }
    completed = *call;
    call->state = SERVICE_CALL_REPLYING;
    port->inflight_calls--;
    server->service_binding = NULL;
    server->service_invocation_id = 0;
    server->service_pager_id = 0;
    uintptr_t server_win_pa = server->ipc_window_paddr;
    spinlock_release(&port->lock);
    spinlock_irq_restore(flags);

    if (server->service_borrowed_handles[0] != NEVA_INVALID_HANDLE
        || server->service_borrowed_handles[1] != NEVA_INVALID_HANDLE) {
        service_release_borrowed_handles(server);
    }
    if (server->service_durable_handles[0] != NEVA_INVALID_HANDLE
        || server->service_durable_handles[1] != NEVA_INVALID_HANDLE) {
        service_forget_durable_handles(server);
    }

    NevaThread* caller = completed.pager_delivery
        ? NULL : service_resolve_thread(completed.caller_pid,
                                        completed.caller_sched_index);
    int caller_replaced = 0;
    if (caller && !completed.pager_delivery) {
        NevaThread* caller_leader = thread_process_leader(caller);
        uint32_t current_exec_gen = caller_leader && caller_leader->service_process
            ? __atomic_load_n(&caller_leader->service_process->exec_generation,
                              __ATOMIC_ACQUIRE)
            : 0U;
        if (caller->address_space != completed.caller_address_space
            || current_exec_gen != completed.caller_exec_generation) {
            caller_replaced = 1;
        }
    }

    uint64_t reply_result = frame->x[2];
    uintptr_t reply_src_pa = completed.payload_paddr
        ? completed.payload_paddr : server_win_pa;
    if (caller && !caller_replaced && reply_src_pa
        && completed.payload_length && completed.payload_writable
        && copy_to_user(caller->address_space,
                        completed.payload_user_vaddr,
                        physical_to_kernel(reply_src_pa),
                        completed.payload_length) < 0) {
        reply_result = (uint64_t)(int64_t)NEVA_STATUS_FAULT;
    }
    // Keep persistent receive window mapped across calls; only reset active len
    // (or unmap if a non-persistent window was installed).
    ipc_window_clear_active_len(server);

    neva_handle_t reply_handle = NEVA_INVALID_HANDLE;
    if (src_reply_handle != NEVA_INVALID_HANDLE) {
        if (caller && !caller_replaced) {
            reply_handle = process_handle_move(
                server, caller, src_reply_handle, HANDLE_RIGHT_KNOWN_MASK);
            if (reply_handle == NEVA_INVALID_HANDLE) {
                // Unconditionally release server's reply handle even when
                // moving into the caller failed (VFSD-PERF-10).
                (void)process_handle_release(server, src_reply_handle);
                reply_result = (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
            }
        } else {
            // Unconditionally release server's reply handle even when the
            // caller died or exec'd before reply commit (VFSD-PERF-10).
            (void)process_handle_release(server, src_reply_handle);
        }
    }

    int committed = 0;
    int found_slot = 0;
    flags = spinlock_acquire_irqsave(&port->lock);
    if (idx < port->inflight_limit) {
        call = &port->calls[idx];
        if (call->state == SERVICE_CALL_REPLYING
            && call->invocation_id == invocation) {
            found_slot = 1;
            if (caller_replaced) {
                if (completed.payload_length <= port->payload_bytes) {
                    port->payload_bytes -= completed.payload_length;
                }
                service_port_free_slot_locked(port, idx);
            } else if (completed.asynchronous) {
                call->state = SERVICE_CALL_COMPLETED;
                call->result = reply_result;
                call->reply_handle = reply_handle;
                committed = 1;
            } else {
                if (completed.payload_length <= port->payload_bytes) {
                    port->payload_bytes -= completed.payload_length;
                }
                service_port_free_slot_locked(port, idx);
                committed = 1;
            }
        }
    }
    spinlock_release(&port->lock);
    spinlock_irq_restore(flags);

    if (!committed) {
        if (found_slot && caller_replaced) {
            service_release_call_resources_no_port_lock(&completed);
            object_release(&port->base);
        }
        if (caller && reply_handle != NEVA_INVALID_HANDLE) {
            (void)process_handle_release(caller, reply_handle);
        }
        if (caller) scheduler_thread_release(caller);
        object_release(object);
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_CANCELLED;
        return 0;
    }

    if (completed.pager_delivery) {
        service_reply_finish_pager(port, &completed, reply_result, server);
    } else if (!completed.asynchronous) {
        service_release_call_resources_no_port_lock(&completed);
        if (caller
            && !service_wake_sync_caller_thread(caller, reply_result,
                                                reply_handle)
            && reply_handle != NEVA_INVALID_HANDLE) {
            (void)process_handle_release(caller, reply_handle);
        }
        object_release(&port->base);
    } else if (caller) {
        service_try_wake_async_waiter(port, caller, invocation,
                                      completed.async_slot);
    }
    if (caller) scheduler_thread_release(caller);
    object_release(object);
    frame->x[0] = NEVA_STATUS_OK;
    return 0;
}
