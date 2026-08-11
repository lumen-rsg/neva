#include "capability_backend.h"

#include "libneva.h"

#define INITD_CONTROL_READY 1U
#define INITD_CONTROL_WATCHDOG 2U
#define INITD_CONTROL_INTERFACE 0x494E495444435452ULL

static uint32_t startup_handle(const char* name, uint32_t type) {
    NevaStartupHandleV1 record;
    if (neva_startup_find(name, &record) != NEVA_STATUS_OK
        || (type != 0 && record.object_type != type)) {
        return NEVA_INVALID_HANDLE;
    }
    return record.handle;
}

static uint32_t create_domain(uint32_t factory, uint32_t flags) {
    NevaDomainLimitsV1 limits = {
        .magic = NEVA_DOMAIN_LIMITS_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(limits),
        .flags = flags,
        .max_processes = 1,
        .max_handles = 31,
        .max_reserved_pages = VM_LIMIT_RESERVED_PAGES,
        .max_committed_private_pages = VM_LIMIT_COMMITTED_PRIVATE_PAGES,
        .max_resident_pages = VM_LIMIT_RESIDENT_PAGES,
        .max_shared_mapped_pages = VM_LIMIT_SHARED_MAPPED_PAGES,
        .max_pinned_pages = VM_LIMIT_PINNED_PAGES,
    };
    int64_t result = sys_factory_create_domain(factory, &limits);
    return result > 0 && result <= UINT32_MAX ? (uint32_t)result : 0;
}

static InitStatus prepare_control(InitCapabilityBackend* context,
                                  uint16_t unit) {
    NevaServicePortCreateV1 create = {
        .magic = NEVA_SERVICE_PORT_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(create),
        .queue_limit = 2,
        .inflight_limit = 2,
        .interface_id = INITD_CONTROL_INTERFACE + unit + 1U,
    };
    int64_t port = (int64_t)sys_rpc(
        context->factory, PROCESS_FACTORY_RPC_CREATE_SERVICE_PORT,
        (uint64_t)(uintptr_t)&create, sizeof(create));
    if (port <= 0 || port > UINT32_MAX) return INIT_STATUS_BACKEND;
    context->control_port[unit] = (uint32_t)port;

    NevaRemoteMintV1 mint = {
        .magic = NEVA_REMOTE_MINT_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(mint),
        .rights = (1U << (INITD_CONTROL_READY - 1U))
            | (1U << (INITD_CONTROL_WATCHDOG - 1U)),
        .interface_id = create.interface_id,
    };
    int64_t remote = (int64_t)sys_rpc(
        context->control_port[unit], SERVICE_PORT_RPC_MINT_REMOTE,
        (uint64_t)(uintptr_t)&mint, sizeof(mint));
    if (remote <= 0 || remote > UINT32_MAX) return INIT_STATUS_BACKEND;
    context->control_remote[unit] = (uint32_t)remote;

    NevaServicePortBindV1 bind = {
        .magic = NEVA_SERVICE_BIND_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(bind),
        .expected_generation = 1,
        .domain_handle = context->init_domain,
    };
    int64_t binding = (int64_t)sys_rpc(
        context->control_port[unit], SERVICE_PORT_RPC_BIND,
        (uint64_t)(uintptr_t)&bind, sizeof(bind));
    if (binding <= 0 || binding > UINT32_MAX) return INIT_STATUS_BACKEND;
    context->control_binding[unit] = (uint32_t)binding;
    return INIT_STATUS_OK;
}

InitStatus initd_capability_backend_init(InitCapabilityBackend* context,
                                         const InitManifest* manifest) {
    if (!context || !manifest) return INIT_STATUS_INVALID_ARGUMENT;
    memset(context, 0, sizeof(*context));
    context->factory = startup_handle(
        "factory", NEVA_OBJECT_TYPE_PROCESS_FACTORY);
    context->bundle = startup_handle(
        "bundle", NEVA_OBJECT_TYPE_BOOT_BUNDLE);
    context->console = startup_handle("console", 0);
    context->system = startup_handle("system", 0);
    context->vfs = startup_handle("vfs", 0);
    context->credential = startup_handle("credential", 0);
    context->init_domain = startup_handle(
        "domain", NEVA_OBJECT_TYPE_SERVICE_DOMAIN);
    if (!context->factory || !context->bundle || !context->console
        || !context->system || !context->vfs || !context->credential
        || !context->init_domain) {
        return INIT_STATUS_BACKEND;
    }
    context->virtual_cookie = 0x80000000U;
    for (uint16_t unit = 0; unit < manifest->unit_count; unit++) {
        if (manifest->units[unit].kind == INIT_UNIT_SERVICE
            && manifest->units[unit].service_type == INIT_SERVICE_NOTIFY
            && prepare_control(context, unit) != INIT_STATUS_OK) {
            return INIT_STATUS_BACKEND;
        }
    }
    return INIT_STATUS_OK;
}

static int provider_handle(InitCapabilityBackend* context,
                           const InitManifest* manifest,
                           const InitCapability* capability,
                           uint32_t* handle) {
    const char* provider = init_manifest_string(manifest, capability->provider);
    if (!provider || !handle) return -1;
    if (init_manifest_string_equals(
            manifest, capability->provider, "bootstrap.vfs")) {
        *handle = context->vfs;
    } else if (init_manifest_string_equals(
                   manifest, capability->provider, "bootstrap.credential")) {
        *handle = context->credential;
    } else if (init_manifest_string_equals(
                   manifest, capability->provider, "bootstrap.system")) {
        *handle = context->system;
    } else {
        return -1;
    }
    return 0;
}

static InitStatus append_binding(uint8_t* blob, uint16_t* count,
                                 uint32_t* name_cursor, uint32_t source,
                                 uint32_t rights, uint8_t transfer,
                                 const char* name, size_t name_length) {
    if (*count >= NEVA_SPAWN_MAX_HANDLES || name_length == 0
        || name_length > NEVA_BOOTSTRAP_NAME_MAX
        || *name_cursor > NEVA_SPAWN_SPEC_MAX_BYTES - name_length) {
        return INIT_STATUS_BOUNDS;
    }
    NevaSpawnSpecV1* spec = (NevaSpawnSpecV1*)blob;
    NevaSpawnHandleV1* bindings =
        (NevaSpawnHandleV1*)(blob + spec->bindings_offset);
    memcpy(blob + *name_cursor, name, name_length);
    bindings[*count] = (NevaSpawnHandleV1){
        .source_handle = source,
        .requested_rights = rights,
        .transfer = transfer,
        .name_length = (uint16_t)name_length,
        .name_offset = *name_cursor,
    };
    (*count)++;
    *name_cursor += (uint32_t)name_length;
    return INIT_STATUS_OK;
}

static InitStatus capability_start(void* opaque, const InitManifest* manifest,
                                   uint16_t unit, uint32_t generation,
                                   uint64_t* process_cookie) {
    InitCapabilityBackend* context = (InitCapabilityBackend*)opaque;
    if (!context || !manifest || !process_cookie || unit >= manifest->unit_count) {
        return INIT_STATUS_INVALID_ARGUMENT;
    }
    const InitUnit* definition = &manifest->units[unit];
    if (definition->kind == INIT_UNIT_ENDPOINT
        || definition->kind == INIT_UNIT_MOUNT) {
        *process_cookie = ++context->virtual_cookie;
        return INIT_STATUS_OK;
    }
    if (definition->kind != INIT_UNIT_SERVICE) return INIT_STATUS_BAD_STATE;

    const char* executable_name = init_manifest_string(
        manifest, definition->executable);
    if (!executable_name) return INIT_STATUS_CORRUPT;
    int64_t executable = (int64_t)sys_rpc(
        context->bundle, BOOT_BUNDLE_RPC_OPEN_EXECUTABLE,
        (uint64_t)(uintptr_t)executable_name, definition->executable.length);
    if (executable <= 0 || executable > UINT32_MAX) return INIT_STATUS_BACKEND;

    uint32_t flags = (definition->flags & INITD_UNIT_FLAG_CRITICAL)
        ? NEVA_DOMAIN_FLAG_CRITICAL : 0;
    uint32_t domain = create_domain(context->factory, flags);
    if (!domain) {
        (void)sys_handle_close((uint32_t)executable);
        return INIT_STATUS_BACKEND;
    }

    uint8_t blob[NEVA_SPAWN_SPEC_MAX_BYTES];
    memset(blob, 0, sizeof(blob));
    NevaSpawnSpecV1* spec = (NevaSpawnSpecV1*)blob;
    *spec = (NevaSpawnSpecV1){
        .magic = NEVA_SPAWN_SPEC_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .header_size = sizeof(*spec),
        .executable_handle = (uint32_t)executable,
        .domain_handle = domain,
        .arguments_offset = sizeof(*spec),
        .arguments_length = definition->argv.length == 0
            ? 0 : (uint32_t)definition->argv.length + 1U,
        .argument_count = definition->argv.length == 0 ? 0 : 1,
        .bindings_offset = sizeof(*spec)
            + (definition->argv.length == 0
                   ? 0 : (uint32_t)definition->argv.length + 1U),
        .unit_id = unit + 1U,
        .instance_generation = generation,
    };
    if (definition->argv.length != 0) {
        const char* argv = init_manifest_string(manifest, definition->argv);
        if (!argv) goto fail;
        memcpy(blob + spec->arguments_offset, argv, definition->argv.length);
        blob[spec->arguments_offset + definition->argv.length] = '\0';
    }
    uint32_t name_cursor = spec->bindings_offset
        + NEVA_SPAWN_MAX_HANDLES * sizeof(NevaSpawnHandleV1);
    uint16_t binding_count = 0;
    if (append_binding(blob, &binding_count, &name_cursor, context->console,
                       HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC,
                       NEVA_SPAWN_TRANSFER_COPY, "console", 7) != INIT_STATUS_OK
        || append_binding(blob, &binding_count, &name_cursor, context->system,
                          HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC,
                          NEVA_SPAWN_TRANSFER_COPY, "system", 6)
               != INIT_STATUS_OK) {
        goto fail;
    }
    if (definition->service_type == INIT_SERVICE_NOTIFY
        && append_binding(blob, &binding_count, &name_cursor,
                          context->control_remote[unit],
                          HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC,
                          NEVA_SPAWN_TRANSFER_COPY, "control", 7)
               != INIT_STATUS_OK) {
        goto fail;
    }
    for (uint16_t index = 0; index < manifest->capability_count; index++) {
        const InitCapability* capability = &manifest->capabilities[index];
        if (capability->unit != unit) continue;
        uint32_t source = 0;
        const char* local = init_manifest_string(manifest, capability->name);
        if (!local || provider_handle(context, manifest, capability, &source) < 0) {
            if ((capability->flags & INITD_CAPABILITY_FLAG_OPTIONAL) != 0) continue;
            goto fail;
        }
        uint8_t transfer = (capability->flags & INITD_CAPABILITY_FLAG_MOVE) != 0
            ? NEVA_SPAWN_TRANSFER_MOVE : NEVA_SPAWN_TRANSFER_COPY;
        if (append_binding(blob, &binding_count, &name_cursor, source,
                           capability->rights, transfer, local,
                           capability->name.length) != INIT_STATUS_OK) {
            goto fail;
        }
    }
    spec->binding_count = binding_count;
    uint32_t temporary_names = spec->bindings_offset
        + NEVA_SPAWN_MAX_HANDLES * sizeof(NevaSpawnHandleV1);
    uint32_t final_names = spec->bindings_offset
        + binding_count * sizeof(NevaSpawnHandleV1);
    uint32_t names_length = name_cursor - temporary_names;
    for (uint32_t index = 0; index < names_length; index++) {
        blob[final_names + index] = blob[temporary_names + index];
    }
    NevaSpawnHandleV1* bindings =
        (NevaSpawnHandleV1*)(blob + spec->bindings_offset);
    for (uint16_t index = 0; index < binding_count; index++) {
        bindings[index].name_offset -= temporary_names - final_names;
    }
    spec->names_offset = final_names;
    spec->names_length = names_length;
    spec->total_size = final_names + names_length;
    int64_t process = sys_factory_spawn(context->factory, blob, spec->total_size);
    (void)sys_handle_close((uint32_t)executable);
    if (process <= 0 || process > UINT32_MAX) {
        (void)sys_handle_close(domain);
        return INIT_STATUS_BACKEND;
    }
    context->domain[unit] = domain;
    context->process[unit] = (uint32_t)process;
    *process_cookie = (uint32_t)process;
    neva_print("initd: start unit=");
    neva_println(init_manifest_string(manifest, definition->name));
    return INIT_STATUS_OK;

fail:
    (void)sys_handle_close((uint32_t)executable);
    (void)sys_handle_close(domain);
    return INIT_STATUS_BACKEND;
}

static InitStatus capability_stop(void* opaque, uint16_t unit,
                                  uint32_t generation,
                                  uint64_t process_cookie, int force) {
    (void)generation;
    InitCapabilityBackend* context = (InitCapabilityBackend*)opaque;
    if (!context || unit >= INITD_MAX_UNITS || process_cookie == 0) {
        return INIT_STATUS_INVALID_ARGUMENT;
    }
    if (context->process[unit] == 0) return INIT_STATUS_OK;
    uint32_t method = force ? PROCESS_RPC_TERMINATE : PROCESS_RPC_SIGNAL;
    uint64_t argument = force ? INIT_RESULT_SIGNAL : SIGTERM;
    return (NevaStatus)(int64_t)sys_rpc(
        context->process[unit], method, argument, 0) == NEVA_STATUS_OK
        ? INIT_STATUS_OK : INIT_STATUS_BACKEND;
}

static int capability_enter_rescue(InitCapabilityBackend* context) {
    if (context->rescue_process != 0) return 0;
    static const char rescue_name[] = "rescue";
    int64_t executable = (int64_t)sys_rpc(
        context->bundle, BOOT_BUNDLE_RPC_OPEN_EXECUTABLE,
        (uint64_t)(uintptr_t)rescue_name, sizeof(rescue_name) - 1U);
    if (executable <= 0 || executable > UINT32_MAX) return -1;

    uint32_t domain = create_domain(context->factory, NEVA_DOMAIN_FLAG_CRITICAL);
    if (!domain) {
        (void)sys_handle_close((uint32_t)executable);
        return -1;
    }

    uint8_t blob[sizeof(NevaSpawnSpecV1) + sizeof(NevaSpawnHandleV1) + 7U] = { 0 };
    NevaSpawnSpecV1* spec = (NevaSpawnSpecV1*)blob;
    uint32_t name_offset = sizeof(*spec) + sizeof(NevaSpawnHandleV1);
    *spec = (NevaSpawnSpecV1){
        .magic = NEVA_SPAWN_SPEC_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .header_size = sizeof(*spec),
        .total_size = sizeof(blob),
        .executable_handle = (uint32_t)executable,
        .domain_handle = domain,
        .arguments_offset = sizeof(*spec),
        .bindings_offset = sizeof(*spec),
        .binding_count = 1,
        .names_offset = name_offset,
        .names_length = 7,
        .unit_id = UINT32_MAX,
        .instance_generation = 1,
    };
    NevaSpawnHandleV1* binding =
        (NevaSpawnHandleV1*)(blob + spec->bindings_offset);
    *binding = (NevaSpawnHandleV1){
        .source_handle = context->console,
        .requested_rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
            | HANDLE_RIGHT_RPC,
        .transfer = NEVA_SPAWN_TRANSFER_COPY,
        .name_length = 7,
        .name_offset = name_offset,
    };
    memcpy(blob + name_offset, "console", 7);
    int64_t process = sys_factory_spawn(context->factory, blob, sizeof(blob));
    (void)sys_handle_close((uint32_t)executable);
    if (process <= 0 || process > UINT32_MAX) {
        (void)sys_handle_close(domain);
        return -1;
    }
    context->rescue_process = (uint32_t)process;
    context->rescue_domain = domain;
    return 0;
}

static void capability_terminal_action(void* opaque, uint16_t unit,
                                       InitCriticalAction action,
                                       InitUnitResult result) {
    InitCapabilityBackend* context = (InitCapabilityBackend*)opaque;
    neva_print("initd: terminal action unit=");
    neva_print_int(unit + 1U);
    neva_print(" action=");
    neva_print_int(action);
    neva_print(" result=");
    neva_print_int(result);
    neva_putc('\n');
    if (action == INIT_CRITICAL_RESCUE) {
        if (capability_enter_rescue(context) == 0) {
            neva_println("B2_RESCUE_TARGET: ENTERED");
        } else {
            neva_println("B2_RESCUE_TARGET: FAILED");
        }
    }
}

static const InitBackendVTable capability_vtable = {
    .start = capability_start,
    .request_stop = capability_stop,
    .terminal_action = capability_terminal_action,
};

InitBackend initd_capability_backend(InitCapabilityBackend* context) {
    return (InitBackend){ .vtable = &capability_vtable, .context = context };
}

void initd_capability_poll_controls(InitCapabilityBackend* context,
                                    InitSupervisor* supervisor,
                                    uint64_t now_ms) {
    if (!context || !supervisor) return;
    for (uint16_t unit = 0; unit < supervisor->manifest->unit_count; unit++) {
        uint32_t binding = context->control_binding[unit];
        if (!binding) continue;
        uint64_t receive_now = sys_rpc(
            context->system, SYSTEM_RPC_UPTIME, 0, 0);
        NevaServiceInvocation invocation = sys_service_recv(
            binding, (receive_now + 1U) * 1000000ULL);
        if (invocation.status != NEVA_STATUS_OK) continue;
        InitStatus status = INIT_STATUS_STALE;
        if (invocation.arg0 == (uint64_t)unit + 1U) {
            if (invocation.method == INITD_CONTROL_READY) {
                status = init_supervisor_notify_ready(
                    supervisor, unit, (uint32_t)invocation.arg1, now_ms);
            } else if (invocation.method == INITD_CONTROL_WATCHDOG) {
                status = init_supervisor_notify_watchdog(
                    supervisor, unit, (uint32_t)invocation.arg1, now_ms);
            } else {
                status = INIT_STATUS_INVALID_ARGUMENT;
            }
        }
        (void)sys_service_reply(binding, invocation.invocation,
                                (uint64_t)(int64_t)status, 0);
        if (status == INIT_STATUS_OK && invocation.method == INITD_CONTROL_READY) {
            neva_print("initd: ready unit=");
            neva_println(init_manifest_string(
                supervisor->manifest, supervisor->manifest->units[unit].name));
        }
    }
}

void initd_capability_poll_processes(InitCapabilityBackend* context,
                                     InitSupervisor* supervisor,
                                     uint64_t now_ms) {
    if (!context || !supervisor) return;
    for (uint16_t unit = 0; unit < supervisor->manifest->unit_count; unit++) {
        uint32_t process = context->process[unit];
        if (!process) continue;
        NevaProcessInfoV1 info;
        if ((NevaStatus)(int64_t)sys_rpc(
                process, PROCESS_RPC_QUERY, (uint64_t)(uintptr_t)&info,
                sizeof(info)) != NEVA_STATUS_OK
            || info.state != NEVA_PROCESS_EXITED) {
            continue;
        }
        InitUnitResult result = info.exit_status == 0
            ? INIT_RESULT_SUCCESS : INIT_RESULT_EXIT_CODE;
        uint32_t generation = supervisor->units[unit].generation;
        (void)sys_handle_close(process);
        (void)sys_handle_close(context->domain[unit]);
        context->process[unit] = 0;
        context->domain[unit] = 0;
        (void)init_supervisor_notify_exit(
            supervisor, unit, generation, result, now_ms);
        neva_print("initd: exit unit=");
        neva_println(init_manifest_string(
            supervisor->manifest, supervisor->manifest->units[unit].name));
    }
}
