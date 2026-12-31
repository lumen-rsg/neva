#include "service/service_internal.h"

static NevaStatus map_startup_page(
    NevaThread* child, const NevaSpawnSpecView* view,
    const SpawnHandleTransfer* transfers, NevaObject* const* binding_objects,
    const neva_handle_t* predicted_handles, uint32_t domain_id,
    uint32_t startup_flags) {
    uintptr_t physical = pmm_alloc_committed_page();
    if (!physical) return NEVA_STATUS_NO_MEMORY;
    uint8_t* page = physical_to_kernel(physical);
    uint64_t* words = (uint64_t*)(void*)page;
    for (size_t i = 0; i < MMU_PAGE_SIZE / sizeof(uint64_t); i++) words[i] = 0;

    uint16_t handle_count = (uint16_t)(view->header.binding_count + 2U);
    uint32_t handles_offset = sizeof(NevaStartupInfoV1);
    uint32_t strings_offset = handles_offset
        + handle_count * sizeof(NevaStartupHandleV1);
    uint32_t string_bytes = 13U + view->header.names_length;
    uint32_t total_size = strings_offset + string_bytes;
    if (handle_count > NEVA_STARTUP_MAX_HANDLES
        || string_bytes > NEVA_STARTUP_MAX_STRING_BYTES
        || total_size > MMU_PAGE_SIZE) {
        pmm_free_page(physical);
        return NEVA_STATUS_INVALID_ARGUMENT;
    }

    NevaStartupInfoV1* info = (NevaStartupInfoV1*)page;
    *info = (NevaStartupInfoV1){
        .magic = NEVA_STARTUP_INFO_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .header_size = sizeof(*info),
        .total_size = total_size,
        .generation = 1,
        .process_id = child->id,
        .domain_id = domain_id,
        .handles_offset = handles_offset,
        .strings_offset = strings_offset,
        .handle_count = handle_count,
        .string_bytes = (uint16_t)string_bytes,
        .flags = startup_flags,
        .boot_nonce = prng_next(),
        .unit_id = view->header.unit_id,
        .instance_generation = view->header.instance_generation,
    };
    NevaStartupHandleV1* records = (NevaStartupHandleV1*)(page + handles_offset);
    uint8_t* strings = page + strings_offset;
    const char process_name[] = "process";
    const char domain_name[] = "domain";
    for (uint32_t i = 0; i < sizeof(process_name) - 1U; i++) {
        strings[i] = (uint8_t)process_name[i];
    }
    for (uint32_t i = 0; i < sizeof(domain_name) - 1U; i++) {
        strings[7U + i] = (uint8_t)domain_name[i];
    }
    records[0] = (NevaStartupHandleV1){
        .handle = predicted_handles[0],
        .rights = HANDLE_RIGHT_RPC | HANDLE_RIGHT_SIGNAL
            | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_ADMIN,
        .name_offset = 0,
        .name_length = 7,
        .object_type = NEVA_OBJECT_TYPE_PROCESS,
    };
    records[1] = (NevaStartupHandleV1){
        .handle = predicted_handles[1],
        // A member may prove its owning domain when binding a service port;
        // the capability remains confined to that exact domain object.
        .rights = HANDLE_RIGHT_RPC | HANDLE_RIGHT_SIGNAL | HANDLE_RIGHT_INSPECT
            | HANDLE_RIGHT_ADMIN,
        .name_offset = 7,
        .name_length = 6,
        .object_type = NEVA_OBJECT_TYPE_SERVICE_DOMAIN,
    };
    uint32_t name_cursor = 13;
    for (uint16_t i = 0; i < view->header.binding_count; i++) {
        NevaSpawnHandleV1 binding;
        (void)service_spawn_binding_at(view, i, &binding);
        records[i + 2U] = (NevaStartupHandleV1){
            .handle = predicted_handles[i + 2U],
            .rights = transfers[i].requested_rights,
            .flags = transfers[i].handle_flags,
            .name_offset = (uint16_t)name_cursor,
            .name_length = binding.name_length,
            .object_type = binding_objects[i]->type,
        };
        for (uint16_t j = 0; j < binding.name_length; j++) {
            strings[name_cursor++] = view->bytes[binding.name_offset + j];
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
    uint64_t irq_state = vm_address_lock(&child->address_space->vm);
    NevaStatus status = vm_area_insert(&child->address_space->vm.areas, &spec);
    if (status == NEVA_STATUS_OK
        && mmu_map_page(child->address_space, USER_STARTUP_INFO_BASE, physical,
                        PTE_USER_PRIVATE_RO) < 0) {
        (void)vm_area_remove_owned(
            &child->address_space->vm.areas, USER_STARTUP_INFO_BASE,
            USER_STARTUP_INFO_BASE + USER_PAGE_SIZE, VM_AREA_ANONYMOUS,
            VM_OWNER_STARTUP_INFO);
        status = NEVA_STATUS_NO_MEMORY;
    }
    vm_address_unlock(&child->address_space->vm, irq_state);
    if (status != NEVA_STATUS_OK) pmm_free_page(physical);
    return status;
}

static int reserved_bootstrap_name(const NevaSpawnSpecView* view,
                                   const NevaSpawnHandleV1* binding) {
    const uint8_t* name = view->bytes + binding->name_offset;
    const char process[] = "process";
    const char domain[] = "domain";
    int process_match = binding->name_length == sizeof(process) - 1U;
    int domain_match = binding->name_length == sizeof(domain) - 1U;
    for (uint16_t i = 0; i < binding->name_length; i++) {
        if (process_match && name[i] != (uint8_t)process[i]) process_match = 0;
        if (domain_match && name[i] != (uint8_t)domain[i]) domain_match = 0;
    }
    return process_match || domain_match;
}

NevaStatus proc_factory_authorize_user(NevaProcessFactory* factory,
                                       NevaThread* caller, int claim) {
    if (!factory || !caller) return NEVA_STATUS_INVALID_ARGUMENT;
    if (!factory->user_scoped) return NEVA_STATUS_OK;
    NevaThread* owner = thread_process_leader(caller);
    if (!owner) return NEVA_STATUS_ACCESS_DENIED;
    uint16_t owner_euid = thread_cred_snapshot(owner).euid;
    if (owner_euid == 0U) return NEVA_STATUS_ACCESS_DENIED;

    uint64_t flags = spinlock_acquire_irqsave(&factory->lock);
    NevaStatus status = NEVA_STATUS_OK;
    if (!factory->owner_bound && claim) {
        factory->owner_pid = owner->id;
        factory->owner_uid = owner_euid;
        factory->owner_bound = 1;
    } else if (factory->owner_bound
               && (factory->owner_pid != owner->id
                   || factory->owner_uid != owner_euid)) {
        status = NEVA_STATUS_ACCESS_DENIED;
    }
    spinlock_release(&factory->lock);
    spinlock_irq_restore(flags);
    return status;
}

NevaStatus proc_factory_spawn(NevaProcessFactory* factory,
                              const NevaMessage* message) {
    if (!message->caller || message->arg1 < sizeof(NevaSpawnSpecV1)
        || message->arg1 > NEVA_SPAWN_SPEC_MAX_BYTES) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    size_t size = (size_t)message->arg1;
    uint8_t* bytes = (uint8_t*)kmalloc(size);
    if (!bytes) return NEVA_STATUS_NO_MEMORY;
    if (copy_from_rpc(message, bytes, (uintptr_t)message->arg0, size) < 0) {
        kfree(bytes);
        return NEVA_STATUS_FAULT;
    }

    NevaSpawnSpecView view;
    NevaStatus status = service_spawn_spec_validate(bytes, size, &view);
    if (status != NEVA_STATUS_OK || view.header.binding_count > 14) {
        kfree(bytes);
        return status == NEVA_STATUS_OK ? NEVA_STATUS_LIMIT_REACHED : status;
    }

    NevaObject* executable = process_handle_acquire_typed(
        message->caller, view.header.executable_handle,
        HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC | HANDLE_RIGHT_EXECUTE
            | HANDLE_RIGHT_EXECUTE_MAP,
        NEVA_OBJECT_FILE, NULL);
    NevaObject* domain_object = process_handle_acquire_typed(
        message->caller, view.header.domain_handle, HANDLE_RIGHT_ADMIN,
        NEVA_OBJECT_SERVICE_DOMAIN, NULL);
    if (!executable || !domain_object) {
        object_release(executable);
        object_release(domain_object);
        kfree(bytes);
        return NEVA_STATUS_BAD_HANDLE;
    }
    NevaServiceDomain* domain = (NevaServiceDomain*)domain_object;
    if (domain->factory != factory) {
        object_release(executable);
        object_release(domain_object);
        kfree(bytes);
        return NEVA_STATUS_ACCESS_DENIED;
    }

    SpawnHandleTransfer transfers[NEVA_SPAWN_MAX_HANDLES] = { 0 };
    NevaObject* binding_objects[NEVA_SPAWN_MAX_HANDLES] = { 0 };
    for (uint16_t i = 0; i < view.header.binding_count; i++) {
        NevaSpawnHandleV1 binding;
        (void)service_spawn_binding_at(&view, i, &binding);
        if (reserved_bootstrap_name(&view, &binding)) {
            status = NEVA_STATUS_ALREADY_EXISTS;
            goto release_pins;
        }
        uint32_t rights = 0;
        NevaObject* object = process_handle_acquire(
            message->caller, binding.source_handle,
            binding.requested_rights | HANDLE_RIGHT_TRANSFER, &rights);
        uint32_t flags = 0;
        if (!object || process_handle_get_flags(message->caller,
                                                binding.source_handle,
                                                &flags) != NEVA_STATUS_OK
            || flags != binding.handle_flags) {
            object_release(object);
            status = NEVA_STATUS_BAD_HANDLE;
            goto release_pins;
        }
        transfers[i] = (SpawnHandleTransfer){
            .source_handle = binding.source_handle,
            .pinned_object = object,
            .requested_rights = binding.requested_rights,
            .handle_flags = binding.handle_flags,
            .move = binding.transfer == NEVA_SPAWN_TRANSFER_MOVE,
        };
        binding_objects[i] = object;
    }

    // The retained, verified BootBundle file already owns immutable bytes.
    // Borrow them rather than imposing the contiguous heap limit on boot ELFs.
    const void* image = NULL;
    void* snapshot = NULL;
    uint32_t image_size = 0;
    if (boot_bundle_executable_view(executable, &image, &image_size) == 0) {
        status = NEVA_STATUS_OK;
    } else {
        status = service_read_boot_image(executable, &snapshot, &image_size);
        image = snapshot;
    }
    if (status != NEVA_STATUS_OK) goto release_pins;
    status = proc_factory_authorize_user(factory, message->caller, 1);
    if (status != NEVA_STATUS_OK) {
        kfree(snapshot);
        goto release_pins;
    }
    if (scheduler_reserve_thread() < 0) {
        kfree(snapshot);
        status = NEVA_STATUS_LIMIT_REACHED;
        goto release_pins;
    }

    NevaThread* child = NULL;
    status = process_construct_capability(
        image, image_size, bytes + view.header.arguments_offset,
        view.header.arguments_length, view.header.argument_count,
        message->caller, &child);
    kfree(snapshot);
    if (status != NEVA_STATUS_OK) {
        scheduler_cancel_thread_reservation();
        goto release_pins;
    }
    child->capability_sandboxed = 1;
    const NevaThread* caller_leader = message->caller->thread_group_leader
        ? message->caller->thread_group_leader : message->caller;
    child->parent_pid = caller_leader->id;

    uint32_t child_handle_count = (uint32_t)view.header.binding_count + 2U;
    neva_handle_t predicted[NEVA_STARTUP_MAX_HANDLES] = { 0 };
    predicted[0] = view.header.binding_count + 1U;
    predicted[1] = view.header.binding_count + 2U;
    for (uint16_t i = 0; i < view.header.binding_count; i++) {
        predicted[i + 2U] = i + 1U;
    }
    status = map_startup_page(child, &view, transfers, binding_objects,
                              predicted, domain->domain_id, 0);
    if (status != NEVA_STATUS_OK) {
        scheduler_cancel_thread_reservation();
        process_destroy_unpublished(child);
        goto release_pins;
    }

    VmQuota child_quota;
    vm_quota_snapshot(&child->address_space->vm, &child_quota);
    status = proc_domain_reserve_process(domain, &child_quota, child_handle_count);
    if (status != NEVA_STATUS_OK) {
        scheduler_cancel_thread_reservation();
        process_destroy_unpublished(child);
        goto release_pins;
    }

    NevaProcessObject* process = proc_object_create(
        child, domain, (view.header.flags & NEVA_SPAWN_FLAG_START_SUSPENDED)
                           ? NEVA_PROCESS_SUSPENDED : NEVA_PROCESS_RUNNING);
    if (!process) {
        proc_domain_release_reservation(domain, &child_quota, child_handle_count,
                                        child->id);
        scheduler_cancel_thread_reservation();
        process_destroy_unpublished(child);
        status = NEVA_STATUS_NO_MEMORY;
        goto release_pins;
    }
    process->parent_process_id = message->caller->id;
    process->reserved_quota = child_quota;
    process->reserved_handles = child_handle_count;

    neva_handle_t child_handles[NEVA_STARTUP_MAX_HANDLES] = { 0 };
    neva_handle_t caller_process = NEVA_INVALID_HANDLE;
    status = process_handle_commit_spawn(
        message->caller, child, &process->base, &domain->base, transfers,
        view.header.binding_count, child_handles, &caller_process);
    if (status != NEVA_STATUS_OK) {
        proc_domain_release_reservation(domain, &child_quota, child_handle_count,
                                        child->id);
        scheduler_cancel_thread_reservation();
        process_destroy_unpublished(child);
        process->base.vtable->destroy(&process->base);
        goto release_pins;
    }
    for (uint16_t i = 0; i < child_handle_count; i++) {
        if (child_handles[i] != predicted[i]) {
            if (caller_process != NEVA_INVALID_HANDLE) {
                (void)process_handle_release(message->caller, caller_process);
            }
            proc_domain_release_reservation(domain, &child_quota,
                                            child_handle_count, child->id);
            scheduler_cancel_thread_reservation();
            process_destroy_unpublished(child);
            status = NEVA_STATUS_BAD_STATE;
            goto release_pins;
        }
    }

    object_acquire(&process->base); // Scheduler lifecycle ownership.
    child->service_process = process;
    child->service_domain = domain;
    child->intrinsic_process_handle = child_handles[0];
    if (proc_domain_publish_member(domain, child->id) < 0) {
        if (caller_process != NEVA_INVALID_HANDLE) {
            (void)process_handle_release(message->caller, caller_process);
        }
        proc_domain_release_reservation(domain, &child_quota,
                                        child_handle_count, child->id);
        child->service_process = NULL;
        child->service_domain = NULL;
        object_release(&process->base);
        scheduler_cancel_thread_reservation();
        process_destroy_unpublished(child);
        status = NEVA_STATUS_BAD_STATE;
        goto release_pins;
    }
    vm_quota_set_parent(&child->address_space->vm, domain,
                        proc_domain_quota_charge, proc_domain_quota_release);
    // Address-space teardown releases the live aggregate charges. Only the
    // process and handle reservation remain for lifecycle teardown.
    process->reserved_quota = (VmQuota){ 0 };
    status = process_publish_capability(
        child, (view.header.flags & NEVA_SPAWN_FLAG_START_SUSPENDED) != 0);
    if (status != NEVA_STATUS_OK) {
        if (caller_process != NEVA_INVALID_HANDLE) {
            (void)process_handle_release(message->caller, caller_process);
        }
        proc_domain_release_reservation(domain, &process->reserved_quota,
                                        process->reserved_handles,
                                        process->process_id);
        object_release(&process->base);
        scheduler_cancel_thread_reservation();
        goto release_pins;
    }
    status = (NevaStatus)caller_process;

release_pins:
    for (uint16_t i = 0; i < view.header.binding_count; i++) {
        object_release(binding_objects[i]);
    }
    object_release(executable);
    object_release(domain_object);
    kfree(bytes);
    (void)factory;
    return status;
}
