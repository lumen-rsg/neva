#include "service/service_internal.h"

static uint64_t remote_rpc(NevaObject* object, const NevaMessage* message);

static void remote_destroy(NevaObject* object) {
    NevaRemoteObject* remote = (NevaRemoteObject*)object;
    NevaServicePort* port = remote->port;
    NevaEvent* event = NULL;
    uint64_t flags = spinlock_acquire_irqsave(&port->lock);
    if (remote->prev) {
        remote->prev->next = remote->next;
    } else if (port->remotes == remote) {
        port->remotes = remote->next;
    }
    if (remote->next) remote->next->prev = remote->prev;
    remote->prev = NULL;
    remote->next = NULL;
    if (port->current_binding && port->current_binding->receive_event) {
        event = (NevaEvent*)object_acquire(&port->current_binding->receive_event->base);
    }
    spinlock_release(&port->lock);
    spinlock_irq_restore(flags);
    if (event) { (void)event_signal(event, 1); object_release(&event->base); }
    object_release(&port->base);
    kfree(remote);
}

const INevaObjectVTable g_remote_vtable = {
    .destroy = remote_destroy,
    .get_type = NULL,
    .rpc = remote_rpc,
};

int service_remote_type_matches_interface(uint32_t type, uint64_t interface_id) {
    switch (type) {
    case NEVA_OBJECT_REMOTE_OBJECT:
        return 1;
    case NEVA_OBJECT_NAMESPACE_VIEW:
        return interface_id == NEVA_NAMESPACE_INTERFACE_ID;
    case NEVA_OBJECT_DIRECTORY:
        return interface_id == NEVA_DIRECTORY_INTERFACE_ID;
    case NEVA_OBJECT_REMOTE_FILE:
        return interface_id == NEVA_FILE_INTERFACE_ID;
    case NEVA_OBJECT_FILE_DESCRIPTION:
        return interface_id == NEVA_FILE_DESCRIPTION_INTERFACE_ID;
    case NEVA_OBJECT_MOUNT_PROVIDER:
        return interface_id == NEVA_MOUNT_PROVIDER_INTERFACE_ID;
    case NEVA_OBJECT_PAGER_FILE:
        return interface_id == NEVA_PAGER_FILE_INTERFACE_ID;
    case NEVA_OBJECT_TTY_CONTROLLER:
        return interface_id == NEVA_TTY_CONTROLLER_INTERFACE_ID;
    case NEVA_OBJECT_PTY_MASTER:
        return interface_id == NEVA_PTY_MASTER_INTERFACE_ID;
    case NEVA_OBJECT_PTY_SLAVE:
        return interface_id == NEVA_PTY_SLAVE_INTERFACE_ID;
    default:
        return 0;
    }
}

int service_remote_type_valid(uint32_t type) {
    return type == NEVA_OBJECT_REMOTE_OBJECT
        || type == NEVA_OBJECT_NAMESPACE_VIEW
        || type == NEVA_OBJECT_DIRECTORY
        || type == NEVA_OBJECT_REMOTE_FILE
        || type == NEVA_OBJECT_FILE_DESCRIPTION
        || type == NEVA_OBJECT_MOUNT_PROVIDER
        || type == NEVA_OBJECT_PAGER_FILE
        || type == NEVA_OBJECT_TTY_CONTROLLER
        || type == NEVA_OBJECT_PTY_MASTER
        || type == NEVA_OBJECT_PTY_SLAVE;
}

static uint64_t remote_rpc(NevaObject* object, const NevaMessage* message) {
    NevaRemoteObject* remote = (NevaRemoteObject*)object;
    if (message && message->caller && (message->method == REMOTE_OBJECT_RPC_GET_OPEN_FLAGS
        || message->method == REMOTE_OBJECT_RPC_SET_OPEN_FLAGS)) {
        if ((remote->base.type != NEVA_OBJECT_PTY_MASTER && remote->base.type != NEVA_OBJECT_PTY_SLAVE)
            || message->arg1 || message->arg2 || (message->arg0 & ~NEVA_REMOTE_OPEN_NONBLOCK)) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        uint64_t flags = spinlock_acquire_irqsave(&remote->port->lock);
        if (message->method == REMOTE_OBJECT_RPC_SET_OPEN_FLAGS) remote->open_flags = (uint32_t)message->arg0;
        uint32_t result = remote->open_flags;
        spinlock_release(&remote->port->lock);
        spinlock_irq_restore(flags);
        return result;
    }
    if (!message || !message->caller || message->method != REMOTE_OBJECT_RPC_QUERY) {
        return (uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED;
    }
    if (message->arg1 == sizeof(NevaRemoteObjectInfoV2)) {
        NevaRemoteObjectInfoV2 info = {
            .magic = NEVA_REMOTE_INFO_MAGIC,
            .version = NEVA_SERVICE_ABI_VERSION,
            .size = sizeof(info),
            .generation = remote->port->generation,
            .rights = remote->method_rights,
            .flags = remote->flags,
            .object_type = remote->base.type,
            .interface_id = remote->interface_id,
            .object_id = remote->object_id,
            .port_id = remote->port->port_id,
        };
        return copy_to_rpc(message, (uintptr_t)message->arg0, &info,
                           sizeof(info)) < 0
            ? (uint64_t)(int64_t)NEVA_STATUS_FAULT : NEVA_STATUS_OK;
    }
    if (message->arg1 != sizeof(NevaRemoteObjectInfoV1)) {
        return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaRemoteObjectInfoV1 info = {
        .magic = NEVA_REMOTE_INFO_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(info),
        .generation = remote->port->generation,
        .rights = remote->method_rights,
        .flags = remote->flags,
        .interface_id = remote->interface_id,
    };
    return copy_to_rpc(message, (uintptr_t)message->arg0, &info, sizeof(info)) < 0
        ? (uint64_t)(int64_t)NEVA_STATUS_FAULT : NEVA_STATUS_OK;
}
