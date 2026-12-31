#include "service/service_internal.h"
#include "logical_device.h"

static uint64_t port_rpc(NevaObject* object, const NevaMessage* message);

void service_port_link_remote_locked(NevaServicePort* port,
                                     NevaRemoteObject* remote) {
    remote->prev = NULL;
    remote->next = port->remotes;
    if (port->remotes) port->remotes->prev = remote;
    port->remotes = remote;
}

static int port_allows_mint_v2(const NevaServicePort* port, uint32_t object_type,
                               uint64_t interface_id) {
    if (!port || interface_id == 0
        || !service_remote_type_matches_interface(object_type, interface_id)) {
        return 0;
    }
    if (port->factory && port->factory->user_scoped) {
        return object_type == NEVA_OBJECT_REMOTE_OBJECT
            && interface_id == port->interface_id;
    }
    if (interface_id == port->interface_id) return 1;
    if (port->interface_id == NEVA_BLOCK_VOLUME_INTERFACE_ID) {
        return object_type == NEVA_OBJECT_REMOTE_OBJECT
            && interface_id == NEVA_BLOCK_QUEUE_INTERFACE_ID;
    }
    if (port->interface_id == NEVA_MOUNT_PROVIDER_INTERFACE_ID
        || port->interface_id == NEVA_NAMESPACE_INTERFACE_ID) {
        return interface_id == NEVA_DIRECTORY_INTERFACE_ID
            || interface_id == NEVA_FILE_INTERFACE_ID
            || interface_id == NEVA_FILE_DESCRIPTION_INTERFACE_ID
            || interface_id == NEVA_PAGER_FILE_INTERFACE_ID
            || interface_id == NEVA_MOUNT_PROVIDER_INTERFACE_ID
            || interface_id == NEVA_NAMESPACE_INTERFACE_ID;
    }
    if (port->interface_id == NEVA_TTY_CONTROLLER_INTERFACE_ID) {
        return interface_id == NEVA_PTY_MASTER_INTERFACE_ID
            || interface_id == NEVA_PTY_SLAVE_INTERFACE_ID;
    }
    if (port->interface_id == NEVA_DEVICE_MANAGER_INTERFACE_ID) {
        return object_type == NEVA_OBJECT_REMOTE_OBJECT
            && interface_id == NEVA_LOGICAL_DEVICE_INTERFACE_ID;
    }
    return 0;
}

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
    const NevaThread* owner = caller && caller->thread_group_leader
        ? caller->thread_group_leader : caller;
    if (!object || object->type != NEVA_OBJECT_SERVICE_PORT || !owner
        || !owner->service_domain || !generation_out) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaServicePort* port = (NevaServicePort*)object;
    uint64_t flags = spinlock_acquire_irqsave(&port->lock);
    NevaServiceBinding* binding = port->current_binding;
    NevaStatus status = NEVA_STATUS_OK;
    if (!binding || binding->state != NEVA_SERVICE_BINDING_CURRENT
        || binding->generation != port->generation) {
        status = NEVA_STATUS_BAD_STATE;
    } else if (binding->owner_pid != owner->id
               || binding->domain != owner->service_domain) {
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
        if (port->calls && port->inflight_limit > 0U) {
            if (port->queue_init) {
                uint32_t occ = service_port_full_mask(port) & ~port->free_mask;
                while (occ != 0U) {
                    uint32_t i = (uint32_t)__builtin_ctz(occ);
                    occ &= occ - 1U;
                    ServiceCall* call = &port->calls[i];
                    if (call->state != SERVICE_CALL_FREE
                        && call->object_id == message->arg0
                        && call->remote_object_type == message->arg1) {
                        count++;
                    }
                }
            } else {
                for (uint32_t i = 0; i < port->inflight_limit; i++) {
                    ServiceCall* call = &port->calls[i];
                    if (call->state != SERVICE_CALL_FREE
                        && call->object_id == message->arg0
                        && call->remote_object_type == message->arg1) {
                        count++;
                    }
                }
            }
        }
        spinlock_release(&port->lock);
        spinlock_irq_restore(flags);
        return count;
    }
    if (message->method == SERVICE_PORT_RPC_VERIFY_REMOTE) {
        if (message->arg0 == 0 || message->arg0 > UINT32_MAX
            || (message->arg1 != 0 && message->arg2 != sizeof(NevaRemoteObjectInfoV2))
            || (message->arg1 == 0 && message->arg2 != 0)) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaObject* target = process_handle_acquire(
            message->caller, (neva_handle_t)message->arg0, 0, NULL);
        if (!target || !service_remote_type_valid(target->type)) {
            object_release(target);
            return (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
        }
        NevaRemoteObject* remote = (NevaRemoteObject*)target;
        if (remote->port != port) {
            object_release(target);
            return (uint64_t)(int64_t)NEVA_STATUS_ACCESS_DENIED;
        }
        NevaStatus status = NEVA_STATUS_OK;
        if (message->arg1 != 0) {
            NevaRemoteObjectInfoV2 info = {
                .magic = NEVA_REMOTE_INFO_MAGIC,
                .version = NEVA_SERVICE_ABI_VERSION,
                .size = sizeof(info),
                .generation = port->generation,
                .rights = remote->method_rights,
                .flags = remote->flags,
                .object_type = remote->base.type,
                .interface_id = remote->interface_id,
                .object_id = remote->object_id,
                .port_id = port->port_id,
            };
            if (copy_to_rpc(message, (uintptr_t)message->arg1, &info,
                            sizeof(info)) < 0) {
                status = NEVA_STATUS_FAULT;
            }
        }
        object_release(target);
        return (uint64_t)(int64_t)status;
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
        object_acquire(&remote->base); // Pin across list publication & registration.
        remote->port = (NevaServicePort*)object_acquire(&port->base);
        remote->interface_id = port->interface_id;
        remote->object_id = 0;
        remote->method_rights = mint.rights;
        remote->flags = mint.flags;
        uint64_t flags = spinlock_acquire_irqsave(&port->lock);
        service_port_link_remote_locked(port, remote);
        spinlock_release(&port->lock);
        spinlock_irq_restore(flags);
        uint32_t rights = HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC
            | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_TRANSFER;
        neva_handle_t handle = process_handle_register(message->caller,
                                                        &remote->base, rights);
        object_release(&remote->base);
        if (handle == NEVA_INVALID_HANDLE) {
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
            || !port_allows_mint_v2(port, mint.object_type, mint.interface_id)
            || mint.object_id == 0 || mint.reserved0 != 0
            || mint.reserved1 != 0) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaRemoteObject* remote = (NevaRemoteObject*)kmalloc(sizeof(*remote));
        if (!remote) return (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
        object_init_typed(&remote->base, &g_remote_vtable,
                          (NevaObjectType)mint.object_type);
        object_acquire(&remote->base); // Pin across list publication & registration.
        remote->port = (NevaServicePort*)object_acquire(&port->base);
        remote->interface_id = mint.interface_id;
        remote->object_id = mint.object_id;
        remote->method_rights = mint.rights;
        remote->flags = mint.flags;
        uint64_t flags = spinlock_acquire_irqsave(&port->lock);
        service_port_link_remote_locked(port, remote);
        spinlock_release(&port->lock);
        spinlock_irq_restore(flags);
        uint32_t rights = HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC
            | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_TRANSFER;
        neva_handle_t handle = process_handle_register(message->caller,
                                                        &remote->base, rights);
        object_release(&remote->base);
        if (handle == NEVA_INVALID_HANDLE) {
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
        NevaThread* owner = thread_process_leader(message->caller);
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
            || owner->service_domain != (NevaServiceDomain*)domain_object) {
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
        object_acquire(&binding->base); // Local pin across admission & registration.
        binding->port = (NevaServicePort*)object_acquire(&port->base);
        binding->domain = (NevaServiceDomain*)domain_object;
        binding->receive_event = (NevaEvent*)event_object;
        binding->peer_event = NULL;
        binding->owner_pid = owner->id;
        binding->state = NEVA_SERVICE_BINDING_CURRENT;

        uint64_t flags = spinlock_acquire_irqsave(&port->lock);
        int occupied = port->current_binding != NULL;
        if (occupied || bind.expected_generation != port->generation) {
            binding->state = NEVA_SERVICE_BINDING_RETIRED;
            spinlock_release(&port->lock);
            spinlock_irq_restore(flags);
            object_release(&binding->base);
            return (uint64_t)(int64_t)(occupied
                ? NEVA_STATUS_BUSY : NEVA_STATUS_STALE);
        }
        port->generation++;
        if (port->generation == 0) port->generation = 1;
        binding->generation = port->generation;
        port->current_binding = binding;
        spinlock_release(&port->lock);
        spinlock_irq_restore(flags);

        neva_handle_t handle = process_handle_register(
            message->caller, &binding->base,
            HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC
                | HANDLE_RIGHT_ADMIN | HANDLE_RIGHT_INSPECT);
        if (handle == NEVA_INVALID_HANDLE) {
            service_retire_binding(binding);
            object_release(&binding->base);
            return (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
        }
        object_release(&binding->base);
        return handle;
    }
    return (uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED;
}
