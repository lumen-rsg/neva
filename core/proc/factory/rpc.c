#include "service/service_internal.h"

static uint64_t factory_rpc(NevaObject* object, const NevaMessage* message);

static void factory_destroy(NevaObject* object) {
    kfree(object);
}

const INevaObjectVTable g_factory_vtable = {
    .destroy = factory_destroy,
    .get_type = NULL,
    .rpc = factory_rpc,
};

static uint64_t factory_rpc(NevaObject* object, const NevaMessage* message) {
    NevaProcessFactory* factory = (NevaProcessFactory*)object;
    if (!message || !message->caller) return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
    if (message->method == PROCESS_FACTORY_RPC_CREATE_JOB_CONTROL) {
        if (factory != &g_root_factory) {
            return (uint64_t)(int64_t)NEVA_STATUS_ACCESS_DENIED;
        }
        return proc_factory_create_job_control(message);
    }
    if (message->method == PROCESS_FACTORY_RPC_DERIVE_USER) {
        if (factory != &g_root_factory
            || !service_runtime_is_bootstrap_init(message->caller)
            || message->arg1 != sizeof(NevaUserFactoryCreateV1)) {
            return (uint64_t)(int64_t)NEVA_STATUS_ACCESS_DENIED;
        }
        NevaUserFactoryCreateV1 create;
        if (copy_from_rpc(message, &create, (uintptr_t)message->arg0,
                          sizeof(create)) < 0) {
            return (uint64_t)(int64_t)NEVA_STATUS_FAULT;
        }
        if (create.magic != NEVA_USER_FACTORY_MAGIC
            || create.version != NEVA_SERVICE_ABI_VERSION
            || create.size != sizeof(create) || create.flags != 0
            || create.reserved != 0 || create.max_domains == 0
            || create.max_domains > 4 || create.max_ports > 4
            || !proc_domain_limits_valid(&create.domain_ceiling,
                                         &g_root_factory.ceiling)
            || create.domain_ceiling.flags != 0) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaProcessFactory* derived =
            (NevaProcessFactory*)kmalloc(sizeof(*derived));
        if (!derived) return (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
        object_init_typed(&derived->base, &g_factory_vtable,
                          NEVA_OBJECT_PROCESS_FACTORY);
        derived->ceiling = create.domain_ceiling;
        derived->factory_id = service_next_nonzero(&g_next_factory_id);
        derived->max_domains = create.max_domains;
        derived->max_ports = create.max_ports;
        derived->user_scoped = 1;
        neva_handle_t handle = process_handle_register(
            message->caller, &derived->base,
            HANDLE_RIGHT_RPC | HANDLE_RIGHT_ADMIN | HANDLE_RIGHT_TRANSFER);
        if (handle == NEVA_INVALID_HANDLE) {
            derived->base.vtable->destroy(&derived->base);
            return (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
        }
        return handle;
    }
    NevaStatus authorization = proc_factory_authorize_user(
        factory, message->caller, 0);
    if (authorization != NEVA_STATUS_OK) {
        return (uint64_t)(int64_t)authorization;
    }
    if (message->method == PROCESS_FACTORY_RPC_CREATE_DOMAIN) {
        if (message->arg1 != sizeof(NevaDomainLimitsV1)) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaDomainLimitsV1 limits;
        if (copy_from_rpc(message, &limits, (uintptr_t)message->arg0,
                          sizeof(limits)) < 0) {
            return (uint64_t)(int64_t)NEVA_STATUS_FAULT;
        }
        if (!proc_domain_limits_valid(&limits, &factory->ceiling)) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        authorization = proc_factory_authorize_user(factory, message->caller, 1);
        if (authorization != NEVA_STATUS_OK) {
            return (uint64_t)(int64_t)authorization;
        }
        NevaServiceDomain* domain = proc_domain_create(factory, &limits);
        if (!domain) return (uint64_t)(int64_t)NEVA_STATUS_LIMIT_REACHED;
        neva_handle_t handle = process_handle_register(
            message->caller, &domain->base,
            HANDLE_RIGHT_RPC | HANDLE_RIGHT_SIGNAL | HANDLE_RIGHT_INSPECT
                | HANDLE_RIGHT_ADMIN
                | (factory->user_scoped ? 0 : HANDLE_RIGHT_TRANSFER));
        if (handle == NEVA_INVALID_HANDLE) {
            domain->base.vtable->destroy(&domain->base);
            return (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
        }
        return handle;
    }
    if (message->method == PROCESS_FACTORY_RPC_SPAWN) {
        return (uint64_t)(int64_t)proc_factory_spawn(factory, message);
    }
    if (message->method == PROCESS_FACTORY_RPC_CREATE_SERVICE_PORT) {
        if (message->arg1 != sizeof(NevaServicePortCreateV1)) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaServicePortCreateV1 create;
        if (copy_from_rpc(message, &create, (uintptr_t)message->arg0,
                          sizeof(create)) < 0) {
            return (uint64_t)(int64_t)NEVA_STATUS_FAULT;
        }
        if (create.magic != NEVA_SERVICE_PORT_MAGIC
            || create.version != NEVA_SERVICE_ABI_VERSION
            || create.size != sizeof(create)
            || (create.flags & ~NEVA_SERVICE_PORT_FLAGS_MASK) != 0
            || create.queue_limit == 0
            || create.queue_limit > NEVA_SERVICE_QUEUE_MAX
            || create.inflight_limit == 0
            || create.inflight_limit > NEVA_SERVICE_INFLIGHT_MAX
            || create.reserved != 0 || create.interface_id == 0) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        if (factory->user_scoped
            && (create.flags != 0
                || create.interface_id
                       != NEVA_USER_CATALOG_INTERFACE_BASE
                              + message->caller->euid)) {
            return (uint64_t)(int64_t)NEVA_STATUS_ACCESS_DENIED;
        }
        NevaEvent* activation = NULL;
        if (create.activation_event_handle != NEVA_INVALID_HANDLE) {
            NevaObject* event = process_handle_acquire_typed(
                message->caller, create.activation_event_handle,
                HANDLE_RIGHT_WRITE, NEVA_OBJECT_EVENT, NULL);
            if (!event) return (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
            activation = (NevaEvent*)event;
        }
        if ((create.flags & NEVA_SERVICE_PORT_FLAG_ACTIVATABLE) != 0
            && !activation) {
            object_release(activation ? &activation->base : NULL);
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        authorization = proc_factory_authorize_user(factory, message->caller, 1);
        if (authorization != NEVA_STATUS_OK) {
            object_release(activation ? &activation->base : NULL);
            return (uint64_t)(int64_t)authorization;
        }
        uint64_t factory_flags = spinlock_acquire_irqsave(&factory->lock);
        if (factory->port_count >= factory->max_ports) {
            spinlock_release(&factory->lock);
            spinlock_irq_restore(factory_flags);
            object_release(activation ? &activation->base : NULL);
            return (uint64_t)(int64_t)NEVA_STATUS_LIMIT_REACHED;
        }
        factory->port_count++;
        spinlock_release(&factory->lock);
        spinlock_irq_restore(factory_flags);

        NevaServicePort* port = (NevaServicePort*)kmalloc(sizeof(*port));
        if (!port) {
            factory_flags = spinlock_acquire_irqsave(&factory->lock);
            factory->port_count--;
            spinlock_release(&factory->lock);
            spinlock_irq_restore(factory_flags);
            object_release(activation ? &activation->base : NULL);
            return (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
        }
        object_init_typed(&port->base, &g_port_vtable, NEVA_OBJECT_SERVICE_PORT);
        port->activation_event = activation;
        port->factory = (NevaProcessFactory*)object_acquire(&factory->base);
        port->interface_id = create.interface_id;
        port->generation = 1;
        port->next_invocation = 1;
        port->next_queue_sequence = 1;
        port->flags = create.flags;
        port->queue_limit = create.queue_limit;
        port->inflight_limit = create.inflight_limit;
        port->calls = (ServiceCall*)kmalloc(
            (size_t)create.inflight_limit * sizeof(*port->calls));
        if (!port->calls) {
            if (activation) object_release(&activation->base);
            object_release(&factory->base);
            kfree(port);
            factory_flags = spinlock_acquire_irqsave(&factory->lock);
            factory->port_count--;
            spinlock_release(&factory->lock);
            spinlock_irq_restore(factory_flags);
            return (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
        }

        uint64_t registry_flags = spinlock_acquire_irqsave(&g_port_registry_lock);
        int registry_slot = -1;
        for (uint32_t i = 0; i < 64; i++) {
            if (!g_ports[i]) {
                g_ports[i] = port;
                registry_slot = (int)i;
                break;
            }
        }
        spinlock_release(&g_port_registry_lock);
        spinlock_irq_restore(registry_flags);
        if (registry_slot < 0) {
            if (activation) object_release(&activation->base);
            kfree(port->calls);
            object_release(&factory->base);
            kfree(port);
            factory_flags = spinlock_acquire_irqsave(&factory->lock);
            factory->port_count--;
            spinlock_release(&factory->lock);
            spinlock_irq_restore(factory_flags);
            return (uint64_t)(int64_t)NEVA_STATUS_LIMIT_REACHED;
        }
        neva_handle_t handle = process_handle_register(
            message->caller, &port->base,
            HANDLE_RIGHT_RPC | HANDLE_RIGHT_ADMIN | HANDLE_RIGHT_INSPECT
                | (factory->user_scoped ? 0 : HANDLE_RIGHT_TRANSFER));
        if (handle == NEVA_INVALID_HANDLE) {
            port->base.vtable->destroy(&port->base);
            return (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
        }
        return handle;
    }
    return (uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED;
}
