#include "service/service_internal.h"
#include "logical_device.h"

NevaStatus service_read_boot_image(NevaObject* object, void** output,
                                   uint32_t* output_size) {
    if (!object || object->type != NEVA_OBJECT_FILE || !output || !output_size
        || !object->vtable || !object->vtable->rpc) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaMessage size_message = { .method = FILE_RPC_SIZE };
    uint64_t size64 = object->vtable->rpc(object, &size_message);
    if (size64 == 0 || size64 > 8U * 1024U * 1024U) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint32_t size = (uint32_t)size64;
    uint8_t* bytes = (uint8_t*)kmalloc(size);
    if (!bytes) return NEVA_STATUS_NO_MEMORY;
    NevaMessage seek = { .method = FILE_RPC_SEEK, .arg0 = 0 };
    if (object->vtable->rpc(object, &seek) == (uint64_t)-1) {
        kfree(bytes);
        return NEVA_STATUS_IO;
    }
    uint32_t offset = 0;
    while (offset < size) {
        uint32_t chunk = size - offset;
        if (chunk > FILE_RPC_IO_MAX) chunk = FILE_RPC_IO_MAX;
        NevaMessage read = {
            .method = FILE_RPC_READ,
            .arg0 = (uint64_t)(uintptr_t)(bytes + offset),
            .arg1 = chunk,
        };
        uint64_t count = object->vtable->rpc(object, &read);
        if (count != chunk) {
            kfree(bytes);
            return NEVA_STATUS_IO;
        }
        offset += chunk;
    }
    *output = bytes;
    *output_size = size;
    return NEVA_STATUS_OK;
}

static int bootstrap_finish_process(NevaThread* thread,
                                    NevaServiceDomain* domain,
                                    NevaProcessObject* process,
                                    NevaObject* const* objects,
                                    const uint32_t* rights,
                                    const char* const* names,
                                    const uint16_t* name_lengths,
                                    uint32_t handle_count,
                                    uint32_t unit_id,
                                    int set_bootstrap_init) {
    neva_handle_t handles[8] = { 0 };
    for (uint32_t i = 0; i < handle_count; i++) {
        handles[i] = process_handle_register(thread, objects[i], rights[i]);
        if (handles[i] == NEVA_INVALID_HANDLE) return -1;
    }

    uintptr_t physical = pmm_alloc_committed_page();
    if (!physical) return -1;
    uint8_t* page = physical_to_kernel(physical);
    for (size_t i = 0; i < MMU_PAGE_SIZE; i++) page[i] = 0;
    uint32_t handles_offset = sizeof(NevaStartupInfoV1);
    uint32_t strings_offset = handles_offset
        + handle_count * sizeof(NevaStartupHandleV1);
    uint16_t string_bytes = 0;
    for (uint32_t i = 0; i < handle_count; i++) {
        string_bytes += name_lengths[i];
    }
    NevaStartupInfoV1* info = (NevaStartupInfoV1*)page;
    *info = (NevaStartupInfoV1){
        .magic = NEVA_STARTUP_INFO_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .header_size = sizeof(*info),
        .total_size = strings_offset + string_bytes,
        .generation = 1,
        .process_id = thread->id,
        .domain_id = domain->domain_id,
        .handles_offset = handles_offset,
        .strings_offset = strings_offset,
        .handle_count = (uint16_t)handle_count,
        .string_bytes = string_bytes,
        .flags = NEVA_STARTUP_FLAG_BOOTSTRAP,
        .boot_nonce = prng_next(),
        .unit_id = unit_id,
        .instance_generation = 1,
    };
    NevaStartupHandleV1* records = (NevaStartupHandleV1*)(page + handles_offset);
    uint8_t* strings = page + strings_offset;
    uint16_t cursor = 0;
    for (uint32_t i = 0; i < handle_count; i++) {
        records[i] = (NevaStartupHandleV1){
            .handle = handles[i],
            .rights = rights[i],
            .name_offset = cursor,
            .name_length = name_lengths[i],
            .object_type = objects[i]->type,
        };
        for (uint16_t j = 0; j < name_lengths[i]; j++) {
            strings[cursor++] = (uint8_t)names[i][j];
        }
    }
    VmAreaSpec spec = {
        .start = USER_STARTUP_INFO_BASE,
        .end = USER_STARTUP_INFO_BASE + USER_PAGE_SIZE,
        .prot = VM_PROT_READ,
        .max_prot = VM_PROT_READ,
        .map_flags = VM_MAP_PRIVATE | VM_MAP_DONTFORK,
        .attributes = VM_AREA_RESERVED,
        .kind = VM_AREA_ANONYMOUS,
        .owner_id = VM_OWNER_STARTUP_INFO,
    };
    uint64_t irq_state = vm_address_lock(&thread->address_space->vm);
    NevaStatus status = vm_area_insert(&thread->address_space->vm.areas, &spec);
    if (status == NEVA_STATUS_OK
        && mmu_map_page(thread->address_space, USER_STARTUP_INFO_BASE, physical,
                        PTE_USER_PRIVATE_RO) < 0) {
        status = NEVA_STATUS_NO_MEMORY;
    }
    vm_address_unlock(&thread->address_space->vm, irq_state);
    if (status != NEVA_STATUS_OK) {
        pmm_free_page(physical);
        return -1;
    }
    VmQuota quota;
    vm_quota_snapshot(&thread->address_space->vm, &quota);
    if (proc_domain_reserve_process(domain, &quota, handle_count)
            != NEVA_STATUS_OK) {
        return -1;
    }
    vm_quota_set_parent(&thread->address_space->vm, domain,
                        proc_domain_quota_charge, proc_domain_quota_release);
    process->reserved_quota = (VmQuota){ 0 };
    process->reserved_handles = handle_count;
    object_acquire(&process->base);
    thread->service_process = process;
    thread->service_domain = domain;
    thread->intrinsic_process_handle = handles[2];
    if (proc_domain_publish_member(domain, thread->id) < 0) return -1;
    if (set_bootstrap_init) g_bootstrap_init_process = process;
    return 0;
}

int service_bootstrap_create_devmgr_channel(NevaObject** port_out,
                                            NevaObject** remote_out) {
    if (!g_runtime_ready || !port_out || !remote_out) return -1;
    *port_out = NULL;
    *remote_out = NULL;

    uint64_t factory_flags = spinlock_acquire_irqsave(&g_root_factory.lock);
    if (g_root_factory.port_count >= g_root_factory.max_ports) {
        spinlock_release(&g_root_factory.lock);
        spinlock_irq_restore(factory_flags);
        return -1;
    }
    g_root_factory.port_count++;
    spinlock_release(&g_root_factory.lock);
    spinlock_irq_restore(factory_flags);

    NevaServicePort* port = (NevaServicePort*)kmalloc(sizeof(*port));
    if (!port) {
        factory_flags = spinlock_acquire_irqsave(&g_root_factory.lock);
        g_root_factory.port_count--;
        spinlock_release(&g_root_factory.lock);
        spinlock_irq_restore(factory_flags);
        return -1;
    }
    object_init_typed(&port->base, &g_port_vtable, NEVA_OBJECT_SERVICE_PORT);
    port->factory = (NevaProcessFactory*)object_acquire(&g_root_factory.base);
    port->interface_id = NEVA_DEVICE_MANAGER_INTERFACE_ID;
    port->generation = 1;
    port->next_invocation = 1;
    port->next_queue_sequence = 1;
    port->flags = NEVA_SERVICE_PORT_FLAG_ACTIVATABLE;
    port->queue_limit = 8;
    port->inflight_limit = 8;
    port->calls = (ServiceCall*)kmalloc(8U * sizeof(*port->calls));
    if (!port->calls) {
        object_release(&g_root_factory.base);
        kfree(port);
        factory_flags = spinlock_acquire_irqsave(&g_root_factory.lock);
        g_root_factory.port_count--;
        spinlock_release(&g_root_factory.lock);
        spinlock_irq_restore(factory_flags);
        return -1;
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
        kfree(port->calls);
        object_release(&g_root_factory.base);
        kfree(port);
        factory_flags = spinlock_acquire_irqsave(&g_root_factory.lock);
        g_root_factory.port_count--;
        spinlock_release(&g_root_factory.lock);
        spinlock_irq_restore(factory_flags);
        return -1;
    }

    NevaRemoteObject* remote = (NevaRemoteObject*)kmalloc(sizeof(*remote));
    if (!remote) {
        port->base.vtable->destroy(&port->base);
        return -1;
    }
    object_init_typed(&remote->base, &g_remote_vtable,
                      NEVA_OBJECT_REMOTE_OBJECT);
    remote->port = (NevaServicePort*)object_acquire(&port->base);
    remote->interface_id = NEVA_DEVICE_MANAGER_INTERFACE_ID;
    remote->object_id = 1;
    remote->method_rights = (1U << (DEVMGR_RPC_QUERY - 1U))
        | (1U << (DEVMGR_RPC_LIST - 1U))
        | (1U << (DEVMGR_RPC_OPEN - 1U));
    remote->flags = NEVA_REMOTE_FLAG_ALLOW_ASYNC;
    uint64_t port_flags = spinlock_acquire_irqsave(&port->lock);
    remote->next = port->remotes;
    port->remotes = remote;
    spinlock_release(&port->lock);
    spinlock_irq_restore(port_flags);

    *port_out = object_acquire(&port->base);
    *remote_out = object_acquire(&remote->base);
    return 0;
}

int service_bootstrap_devd_process(NevaThread* thread,
                                   NevaObject* boot_bundle,
                                   NevaObject* devmgr_port) {
    if (!thread || !thread->address_space || !thread->handles || !g_runtime_ready
        || !boot_bundle || boot_bundle->type != NEVA_OBJECT_BOOT_BUNDLE
        || !devmgr_port || devmgr_port->type != NEVA_OBJECT_SERVICE_PORT) {
        return -1;
    }
    NevaDomainLimitsV1 limits = g_root_factory.ceiling;
    limits.flags = NEVA_DOMAIN_FLAG_CRITICAL;
    NevaServiceDomain* domain = proc_domain_create(&g_root_factory, &limits);
    if (!domain) return -1;
    NevaProcessObject* process = proc_object_create(
        thread, domain, NEVA_PROCESS_RUNNING);
    if (!process) return -1;

    NevaObject* console = handle_acquire(1);
    NevaObject* system = handle_acquire(2);
    if (!console || !system) {
        object_release(console);
        object_release(system);
        return -1;
    }
    NevaObject* objects[8] = {
        console, system, &process->base, &domain->base,
        &g_root_factory.base, boot_bundle, device_resource_catalog(),
        devmgr_port,
    };
    uint32_t rights[8] = {
        HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC
            | HANDLE_RIGHT_TRANSFER,
        HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC | HANDLE_RIGHT_TRANSFER,
        HANDLE_RIGHT_RPC | HANDLE_RIGHT_SIGNAL | HANDLE_RIGHT_INSPECT
            | HANDLE_RIGHT_ADMIN,
        HANDLE_RIGHT_RPC | HANDLE_RIGHT_SIGNAL | HANDLE_RIGHT_INSPECT
            | HANDLE_RIGHT_ADMIN,
        HANDLE_RIGHT_RPC | HANDLE_RIGHT_ADMIN,
        HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC | HANDLE_RIGHT_EXECUTE
            | HANDLE_RIGHT_ENUMERATE | HANDLE_RIGHT_INSPECT
            | HANDLE_RIGHT_TRANSFER,
        HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_ENUMERATE
            | HANDLE_RIGHT_ADMIN | HANDLE_RIGHT_TRANSFER,
        HANDLE_RIGHT_RPC | HANDLE_RIGHT_ADMIN | HANDLE_RIGHT_INSPECT,
    };
    const char* names[8] = {
        "console", "system", "process", "domain", "factory",
        "bundle", "devices", "activation",
    };
    uint16_t name_lengths[8] = { 7, 6, 7, 6, 7, 6, 7, 10 };
    int rc = bootstrap_finish_process(
        thread, domain, process, objects, rights, names, name_lengths,
        8U, 2U, 0);
    object_release(console);
    object_release(system);
    return rc;
}

int service_bootstrap_init_process(NevaThread* thread,
                                   NevaObject* boot_bundle,
                                   NevaObject* devmgr_remote) {
    if (!thread || !thread->address_space || !thread->handles || !g_runtime_ready
        || !boot_bundle || boot_bundle->type != NEVA_OBJECT_BOOT_BUNDLE) {
        return -1;
    }
    NevaDomainLimitsV1 limits = g_root_factory.ceiling;
    limits.flags = NEVA_DOMAIN_FLAG_CRITICAL;
    NevaServiceDomain* domain = proc_domain_create(&g_root_factory, &limits);
    if (!domain) return -1;
    NevaProcessObject* process = proc_object_create(
        thread, domain, NEVA_PROCESS_RUNNING);
    if (!process) return -1;

    NevaObject* console = handle_acquire(1);
    NevaObject* system = handle_acquire(2);
    if (!console || !system) {
        object_release(console);
        object_release(system);
        return -1;
    }
    NevaObject* objects[8] = {
        console, system, &process->base, &domain->base,
        &g_root_factory.base, boot_bundle, credential_authority(),
        devmgr_remote ? devmgr_remote : device_resource_catalog(),
    };
    uint32_t rights[8] = {
        HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC
            | HANDLE_RIGHT_ADMIN | HANDLE_RIGHT_TRANSFER,
        HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC | HANDLE_RIGHT_ADMIN
            | HANDLE_RIGHT_TRANSFER,
        HANDLE_RIGHT_RPC | HANDLE_RIGHT_SIGNAL | HANDLE_RIGHT_INSPECT
            | HANDLE_RIGHT_ADMIN,
        HANDLE_RIGHT_RPC | HANDLE_RIGHT_SIGNAL | HANDLE_RIGHT_INSPECT
            | HANDLE_RIGHT_ADMIN,
        HANDLE_RIGHT_RPC | HANDLE_RIGHT_ADMIN,
        HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC | HANDLE_RIGHT_EXECUTE
            | HANDLE_RIGHT_ENUMERATE | HANDLE_RIGHT_INSPECT
            | HANDLE_RIGHT_TRANSFER,
        HANDLE_RIGHT_WRITE | HANDLE_RIGHT_TRANSFER,
        devmgr_remote
            ? (HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT
               | HANDLE_RIGHT_TRANSFER)
            : (HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_ENUMERATE
               | HANDLE_RIGHT_ADMIN | HANDLE_RIGHT_TRANSFER),
    };
    const char* names[8] = {
        "console", "system", "process", "domain", "factory",
        "bundle", "credential", devmgr_remote ? "devmgr" : "devices",
    };
    uint16_t name_lengths[8] = {
        7, 6, 7, 6, 7, 6, 10, devmgr_remote ? 6 : 7,
    };
#ifdef NEVA_B2_INIT_DEATH_TEST
    uint32_t unit_id = 0xB2DEADU;
#else
    uint32_t unit_id = 1U;
#endif
    int rc = bootstrap_finish_process(
        thread, domain, process, objects, rights, names, name_lengths,
        8U, unit_id, 1);
    object_release(console);
    object_release(system);
    return rc;
}
