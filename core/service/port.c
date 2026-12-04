#include "service/service_internal.h"

static uint64_t port_rpc(NevaObject* object, const NevaMessage* message);

static void port_destroy(NevaObject* object) {
    NevaServicePort* port = (NevaServicePort*)object;
    uint64_t flags = spinlock_acquire_irqsave(&g_port_registry_lock);
    for (uint32_t i = 0; i < 64; i++) {
        if (g_ports[i] == port) g_ports[i] = NULL;
    }
    spinlock_release(&g_port_registry_lock);
    spinlock_irq_restore(flags);
    if (port->factory) {
        NevaProcessFactory* factory = port->factory;
        flags = spinlock_acquire_irqsave(&port->factory->lock);
        if (port->factory->port_count > 0) port->factory->port_count--;
        spinlock_release(&port->factory->lock);
        spinlock_irq_restore(flags);
        object_release(&factory->base);
    }
    if (port->activation_event) object_release(&port->activation_event->base);
    kfree(port->calls);
    kfree(port);
}

const INevaObjectVTable g_port_vtable = {
    .destroy = port_destroy,
    .get_type = NULL,
    .rpc = port_rpc,
};

NevaStatus service_port_validate_pager_owner(
        NevaObject* object, const NevaThread* caller,
        uint32_t* generation_out) {
    if (!object || object->type != NEVA_OBJECT_SERVICE_PORT || !caller
        || !caller->service_domain || !generation_out) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaServicePort* port = (NevaServicePort*)object;
    uint64_t flags = spinlock_acquire_irqsave(&port->lock);
    NevaServiceBinding* binding = port->current_binding;
    NevaStatus status = NEVA_STATUS_OK;
    if (!binding || binding->state != NEVA_SERVICE_BINDING_CURRENT
        || binding->generation != port->generation) {
        status = NEVA_STATUS_BAD_STATE;
    } else if (binding->owner_pid != caller->id
               || binding->domain != caller->service_domain) {
        status = NEVA_STATUS_ACCESS_DENIED;
    } else {
        *generation_out = port->generation;
    }
    spinlock_release(&port->lock);
    spinlock_irq_restore(flags);
    return status;
}

static uint64_t port_rpc(NevaObject* object, const NevaMessage* message) {
    NevaServicePort* port = (NevaServicePort*)object;
    if (!message || !message->caller) {
        return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (message->method == SERVICE_PORT_RPC_QUERY) {
        NevaServicePortInfoV1 info;
        uint64_t flags = spinlock_acquire_irqsave(&port->lock);
        info = (NevaServicePortInfoV1){
            .magic = NEVA_SERVICE_PORT_MAGIC,
            .version = NEVA_SERVICE_ABI_VERSION,
            .size = sizeof(info),
            .generation = port->generation,
            .flags = port->flags,
            .queued_calls = port->queued_calls,
            .inflight_calls = port->inflight_calls,
            .queue_limit = port->queue_limit,
            .inflight_limit = port->inflight_limit,
        };
        spinlock_release(&port->lock);
        spinlock_irq_restore(flags);
        return copy_to_rpc(message, (uintptr_t)message->arg0, &info,
                           sizeof(info)) < 0
            ? (uint64_t)(int64_t)NEVA_STATUS_FAULT : NEVA_STATUS_OK;
    }
    if (message->method == SERVICE_PORT_RPC_COUNT_REMOTE) {
        // The ServicePort authority belongs to its provider, not its clients.
        // Dup/fork share remote objects. Pending calls keep the logical endpoint
        // live until their operation finishes, even if its last handle closes.
        uint64_t count = 0;
        uint64_t flags = spinlock_acquire_irqsave(&port->lock);
        for (NevaRemoteObject* remote = port->remotes; remote; remote = remote->next) {
            if (remote->object_id == message->arg0 && remote->base.type == message->arg1) count++;
        }
        for (uint32_t i = 0; i < port->inflight_limit; i++) {
            ServiceCall* call = &port->calls[i];
            if (call->state != SERVICE_CALL_FREE && call->object_id == message->arg0
                && call->remote_object_type == message->arg1) count++;
        }
        spinlock_release(&port->lock);
        spinlock_irq_restore(flags);
        return count;
    }
    if (message->method == SERVICE_PORT_RPC_MINT_REMOTE) {
        if (message->arg1 != sizeof(NevaRemoteMintV1)) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaRemoteMintV1 mint;
        if (copy_from_rpc(message, &mint, (uintptr_t)message->arg0,
                          sizeof(mint)) < 0) {
            return (uint64_t)(int64_t)NEVA_STATUS_FAULT;
        }
        if (mint.magic != NEVA_REMOTE_MINT_MAGIC
            || mint.version != NEVA_SERVICE_ABI_VERSION
            || mint.size != sizeof(mint) || mint.rights == 0
            || (mint.flags & ~NEVA_REMOTE_FLAGS_MASK) != 0
            || mint.interface_id != port->interface_id || mint.reserved != 0) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaRemoteObject* remote = (NevaRemoteObject*)kmalloc(sizeof(*remote));
        if (!remote) return (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
        object_init_typed(&remote->base, &g_remote_vtable,
                          NEVA_OBJECT_REMOTE_OBJECT);
        remote->port = (NevaServicePort*)object_acquire(&port->base);
        remote->interface_id = port->interface_id;
        remote->object_id = 0;
        remote->method_rights = mint.rights;
        remote->flags = mint.flags;
        uint64_t flags = spinlock_acquire_irqsave(&port->lock);
        remote->next = port->remotes;
        port->remotes = remote;
        spinlock_release(&port->lock);
        spinlock_irq_restore(flags);
        uint32_t rights = HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC
            | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_TRANSFER;
        neva_handle_t handle = process_handle_register(message->caller,
                                                        &remote->base, rights);
        if (handle == NEVA_INVALID_HANDLE) {
            remote->base.vtable->destroy(&remote->base);
            return (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
        }
        return handle;
    }
    if (message->method == SERVICE_PORT_RPC_MINT_REMOTE_V2) {
        if (message->arg1 != sizeof(NevaRemoteMintV2)) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaRemoteMintV2 mint;
        if (copy_from_rpc(message, &mint, (uintptr_t)message->arg0,
                          sizeof(mint)) < 0) {
            return (uint64_t)(int64_t)NEVA_STATUS_FAULT;
        }
        if (mint.magic != NEVA_REMOTE_MINT_MAGIC
            || mint.version != NEVA_SERVICE_ABI_VERSION
            || mint.size != sizeof(mint) || mint.rights == 0
            || (mint.flags & ~NEVA_REMOTE_FLAGS_MASK) != 0
            || !service_remote_type_matches_interface(mint.object_type,
                                                      mint.interface_id)
            || mint.object_id == 0 || mint.reserved0 != 0
            || mint.reserved1 != 0) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaRemoteObject* remote = (NevaRemoteObject*)kmalloc(sizeof(*remote));
        if (!remote) return (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
        object_init_typed(&remote->base, &g_remote_vtable,
                          (NevaObjectType)mint.object_type);
        remote->port = (NevaServicePort*)object_acquire(&port->base);
        remote->interface_id = mint.interface_id;
        remote->object_id = mint.object_id;
        remote->method_rights = mint.rights;
        remote->flags = mint.flags;
        uint64_t flags = spinlock_acquire_irqsave(&port->lock);
        remote->next = port->remotes;
        port->remotes = remote;
        spinlock_release(&port->lock);
        spinlock_irq_restore(flags);
        uint32_t rights = HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC
            | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_TRANSFER;
        neva_handle_t handle = process_handle_register(message->caller,
                                                        &remote->base, rights);
        if (handle == NEVA_INVALID_HANDLE) {
            remote->base.vtable->destroy(&remote->base);
            return (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
        }
        return handle;
    }
    if (message->method == SERVICE_PORT_RPC_BIND) {
        if (message->arg1 != sizeof(NevaServicePortBindV1)) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaServicePortBindV1 bind;
        if (copy_from_rpc(message, &bind, (uintptr_t)message->arg0,
                          sizeof(bind)) < 0) {
            return (uint64_t)(int64_t)NEVA_STATUS_FAULT;
        }
        if (bind.magic != NEVA_SERVICE_BIND_MAGIC
            || bind.version != NEVA_SERVICE_ABI_VERSION
            || bind.size != sizeof(bind) || bind.flags != 0
            || bind.reserved[0] != 0 || bind.reserved[1] != 0) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaObject* domain_object = process_handle_acquire_typed(
            message->caller, bind.domain_handle, HANDLE_RIGHT_ADMIN,
            NEVA_OBJECT_SERVICE_DOMAIN, NULL);
        NevaObject* event_object = NULL;
        if (bind.receive_event_handle != NEVA_INVALID_HANDLE) {
            event_object = process_handle_acquire_typed(
                message->caller, bind.receive_event_handle, HANDLE_RIGHT_WRITE,
                NEVA_OBJECT_EVENT, NULL);
        } else {
            NevaEvent* internal_event = event_create(0, 1);
            if (internal_event) {
                event_object = object_acquire(&internal_event->base);
            }
        }
        if (!domain_object || !event_object
            || message->caller->service_domain
                   != (NevaServiceDomain*)domain_object) {
            object_release(domain_object);
            object_release(event_object);
            return (uint64_t)(int64_t)NEVA_STATUS_ACCESS_DENIED;
        }
        NevaServiceBinding* binding =
            (NevaServiceBinding*)kmalloc(sizeof(*binding));
        if (!binding) {
            object_release(domain_object);
            object_release(event_object);
            return (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
        }
        object_init_typed(&binding->base, &g_binding_vtable,
                          NEVA_OBJECT_SERVICE_BINDING);
        binding->port = (NevaServicePort*)object_acquire(&port->base);
        binding->domain = (NevaServiceDomain*)domain_object;
        binding->receive_event = (NevaEvent*)event_object;
        binding->peer_event = NULL;
        binding->owner_pid = message->caller->id;
        binding->state = NEVA_SERVICE_BINDING_CURRENT;

        neva_handle_t handle = process_handle_register(
            message->caller, &binding->base,
            HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC
                | HANDLE_RIGHT_ADMIN | HANDLE_RIGHT_INSPECT);
        if (handle == NEVA_INVALID_HANDLE) {
            binding->base.vtable->destroy(&binding->base);
            return (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
        }

        uint64_t flags = spinlock_acquire_irqsave(&port->lock);
        int occupied = port->current_binding != NULL;
        if (occupied || bind.expected_generation != port->generation) {
            spinlock_release(&port->lock);
            spinlock_irq_restore(flags);
            (void)process_handle_release(message->caller, handle);
            return (uint64_t)(int64_t)(occupied
                ? NEVA_STATUS_BUSY : NEVA_STATUS_STALE);
        }
        port->generation++;
        if (port->generation == 0) port->generation = 1;
        binding->generation = port->generation;
        port->current_binding = binding;
        spinlock_release(&port->lock);
        spinlock_irq_restore(flags);
        return handle;
    }
    return (uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED;
}
