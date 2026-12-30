#include "devd_core.h"

#define INITD_CONTROL_INTERFACE 0x4E455641494E4954ULL
#define INITD_CONTROL_READY 1U
#define DEVD_MAX_RESTARTS 5U
#define DEVD_SUPERVISE_POLL_MS 250ULL

typedef struct {
    uint8_t active;
    uint8_t is_hardware;
    const NevaDriverMatchRule* rule;
    const char* resource_name;
    uint32_t resource_handle;
    uint32_t resource_rights;
    uint32_t port;
    uint32_t proc;
    uint32_t exit_event;
    uint32_t drv_domain;
    uint32_t unit_id;
    uint32_t instance_generation;
    uint32_t restart_count;
    uint64_t logical_id;
    uint64_t aux_logical_id;
} DevdManagedDriver;

typedef struct {
    uint32_t factory;
    uint32_t bundle;
    uint32_t devices;
    uint32_t console;
    uint32_t system;
    uint32_t domain;
    uint32_t control_port;
    uint32_t control_remote;
    uint32_t control_binding;
    uint32_t next_unit_id;
    DevdManagedDriver drivers[NEVA_LOGICAL_DEVICE_MAX];
} DevdContext;

static uint32_t startup_handle(const char* name, uint32_t type) {
    NevaStartupHandleV1 record;
    if (neva_startup_find(name, &record) != NEVA_STATUS_OK
        || (type != 0 && record.object_type != type)) {
        return NEVA_INVALID_HANDLE;
    }
    return record.handle;
}

static size_t str_len(const char* s) {
    size_t len = 0;
    while (s && s[len] != '\0') len++;
    return len;
}

static uint32_t create_port(uint32_t factory, uint64_t interface_id,
                            uint32_t flags) {
    uint32_t activation_event = NEVA_INVALID_HANDLE;
    if ((flags & NEVA_SERVICE_PORT_FLAG_ACTIVATABLE) != 0) {
        int64_t event = sys_event_create(0, 1);
        if (event <= 0 || event > UINT32_MAX) return NEVA_INVALID_HANDLE;
        activation_event = (uint32_t)event;
    }
    NevaServicePortCreateV1 create = {
        .magic = NEVA_SERVICE_PORT_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(create),
        .flags = flags,
        .activation_event_handle = activation_event,
        .queue_limit = 8,
        .inflight_limit = 8,
        .interface_id = interface_id,
    };
    int64_t result = (int64_t)sys_rpc(
        factory, PROCESS_FACTORY_RPC_CREATE_SERVICE_PORT,
        (uint64_t)(uintptr_t)&create, sizeof(create));
    if (activation_event != NEVA_INVALID_HANDLE) {
        (void)sys_handle_close(activation_event);
    }
    return result > 0 && result <= UINT32_MAX ? (uint32_t)result
                                              : NEVA_INVALID_HANDLE;
}

static uint32_t mint_remote(uint32_t port, uint64_t interface_id,
                            uint64_t object_id, uint32_t methods,
                            uint32_t flags) {
    NevaRemoteMintV2 mint = {
        .magic = NEVA_REMOTE_MINT_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(mint),
        .rights = methods,
        .flags = flags,
        .object_type = NEVA_OBJECT_TYPE_REMOTE_OBJECT,
        .interface_id = interface_id,
        .object_id = object_id,
    };
    int64_t result = (int64_t)sys_rpc(
        port, SERVICE_PORT_RPC_MINT_REMOTE_V2,
        (uint64_t)(uintptr_t)&mint, sizeof(mint));
    return result > 0 && result <= UINT32_MAX ? (uint32_t)result
                                              : NEVA_INVALID_HANDLE;
}

static int append_binding(uint8_t blob[NEVA_SPAWN_SPEC_MAX_BYTES],
                          uint16_t* binding_count, uint32_t* name_cursor,
                          uint32_t handle, uint32_t rights,
                          const char* name) {
    size_t len = str_len(name);
    if (*binding_count >= NEVA_SPAWN_MAX_HANDLES
        || *name_cursor + len > NEVA_SPAWN_SPEC_MAX_BYTES) {
        return -1;
    }
    NevaSpawnSpecV1* spec = (NevaSpawnSpecV1*)blob;
    NevaSpawnHandleV1 entry = {
        .source_handle = handle,
        .requested_rights = rights,
        .transfer = NEVA_SPAWN_TRANSFER_COPY,
        .name_offset = *name_cursor,
        .name_length = (uint16_t)len,
    };
    memcpy(blob + spec->bindings_offset
               + (size_t)(*binding_count) * sizeof(entry),
           &entry, sizeof(entry));
    memcpy(blob + *name_cursor, name, len);
    *name_cursor += (uint32_t)len;
    (*binding_count)++;
    spec->binding_count = *binding_count;
    spec->names_length += (uint16_t)len;
    spec->total_size = *name_cursor;
    return 0;
}

static int wait_driver_ready(const DevdContext* ctx, uint32_t unit_id,
                             uint32_t expected_pid) {
    uint64_t now = sys_rpc(ctx->system, SYSTEM_RPC_UPTIME, 0, 0);
    uint64_t deadline = (now + 5000U) * 1000000ULL;
    while (1) {
        NevaServiceInvocation call = sys_service_recv(
            ctx->control_binding, deadline);
        if (call.status != NEVA_STATUS_OK) return -1;
        NevaStatus reply = (call.method == INITD_CONTROL_READY
                            && call.arg0 == unit_id
                            && (expected_pid == 0U
                                || call.caller_pid == expected_pid))
            ? NEVA_STATUS_OK : NEVA_STATUS_ACCESS_DENIED;
        if (sys_service_reply(ctx->control_binding, call.invocation,
                              (uint64_t)(int64_t)reply, 0) != NEVA_STATUS_OK) {
            return -1;
        }
        if (reply == NEVA_STATUS_OK) return 0;
    }
}

static int launch_driver_instance(DevdContext* ctx,
                                  const NevaDriverMatchRule* rule,
                                  uint32_t executable_handle,
                                  const char* resource_name,
                                  uint32_t resource_handle,
                                  uint32_t resource_rights,
                                  uint32_t port,
                                  uint32_t unit_id,
                                  uint32_t instance_generation,
                                  uint32_t* proc_out,
                                  uint32_t* exit_event_out,
                                  uint32_t* domain_out) {
    NevaDomainLimitsV1 limits = {
        .magic = NEVA_DOMAIN_LIMITS_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(limits),
        .flags = 0,
        .max_processes = 1,
        .max_handles = (rule->device_class == NEVA_DEVICE_DISPLAY) ? 511
            : (rule->device_class == NEVA_DEVICE_AUDIO ? 127 : 63),
        .max_reserved_pages = VM_LIMIT_RESERVED_PAGES,
        .max_committed_private_pages = VM_LIMIT_COMMITTED_PRIVATE_PAGES,
        .max_resident_pages = VM_LIMIT_RESIDENT_PAGES,
        .max_shared_mapped_pages = VM_LIMIT_SHARED_MAPPED_PAGES,
        .max_pinned_pages = VM_LIMIT_PINNED_PAGES,
    };
    int64_t drv_domain = sys_factory_create_domain(ctx->factory, &limits);
    if (drv_domain <= 0 || drv_domain > UINT32_MAX) return -1;

    _Alignas(8) uint8_t blob[NEVA_SPAWN_SPEC_MAX_BYTES];
    memset(blob, 0, sizeof(blob));
    NevaSpawnSpecV1* spec = (NevaSpawnSpecV1*)blob;
    *spec = (NevaSpawnSpecV1){
        .magic = NEVA_SPAWN_SPEC_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .header_size = sizeof(*spec),
        .executable_handle = executable_handle,
        .domain_handle = (uint32_t)drv_domain,
        .arguments_offset = sizeof(*spec),
        .bindings_offset = sizeof(*spec),
        .names_offset = sizeof(*spec) + 5U * sizeof(NevaSpawnHandleV1),
        .unit_id = unit_id,
        .instance_generation = instance_generation,
    };
    uint32_t name_cursor = spec->names_offset;
    uint16_t binding_count = 0;
    uint32_t console_rights = HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC;
    if (rule->device_class == NEVA_DEVICE_DISPLAY) {
        console_rights |= HANDLE_RIGHT_READ;
    }
    if (append_binding(blob, &binding_count, &name_cursor, ctx->console,
                       console_rights, "console") < 0
        || append_binding(blob, &binding_count, &name_cursor, ctx->system,
                          HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC, "system") < 0
        || append_binding(blob, &binding_count, &name_cursor, port,
                          HANDLE_RIGHT_RPC | HANDLE_RIGHT_ADMIN
                              | HANDLE_RIGHT_INSPECT,
                          "activation") < 0
        || append_binding(blob, &binding_count, &name_cursor,
                          ctx->control_remote,
                          HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC, "control") < 0
        || append_binding(blob, &binding_count, &name_cursor,
                          resource_handle, resource_rights, resource_name) < 0) {
        (void)sys_handle_close((uint32_t)drv_domain);
        return -1;
    }

    int64_t proc = (int64_t)sys_rpc(
        ctx->factory, PROCESS_FACTORY_RPC_SPAWN,
        (uint64_t)(uintptr_t)blob, spec->total_size);
    if (proc <= 0 || proc > UINT32_MAX) {
        neva_log_kv(NEVA_LOG_ERR, "DEVD: spawn failed for ",
                    rule->driver_artifact);
        (void)sys_handle_close((uint32_t)drv_domain);
        return -1;
    }
    uint32_t expected_pid = 0U;
    NevaProcessInfoV1 proc_info = { 0 };
    if ((NevaStatus)(int64_t)sys_rpc(
            (uint32_t)proc, PROCESS_RPC_QUERY,
            (uint64_t)(uintptr_t)&proc_info, sizeof(proc_info))
        == NEVA_STATUS_OK) {
        expected_pid = proc_info.process_id;
    }

    if (wait_driver_ready(ctx, unit_id, expected_pid) < 0) {
        (void)sys_rpc((uint32_t)proc, PROCESS_RPC_TERMINATE, 0, 0);
        (void)sys_handle_close((uint32_t)proc);
        (void)sys_handle_close((uint32_t)drv_domain);
        return -1;
    }

    int64_t exit_event = (int64_t)sys_rpc(
        (uint32_t)proc, PROCESS_RPC_DUP_EXIT_EVENT, 0, 0);
    *proc_out = (uint32_t)proc;
    *exit_event_out = (exit_event > 0 && exit_event <= UINT32_MAX)
        ? (uint32_t)exit_event : NEVA_INVALID_HANDLE;
    *domain_out = (uint32_t)drv_domain;
    return 0;
}

static int spawn_driver(DevdContext* ctx, NevaDevMgr* mgr,
                        const NevaDriverMatchRule* rule,
                        uint32_t executable_handle,
                        const char* resource_name,
                        uint32_t resource_handle,
                        uint32_t resource_rights,
                        uint8_t is_hardware) {
    uint32_t port = create_port(ctx->factory, rule->interface_id,
                                NEVA_SERVICE_PORT_FLAG_ACTIVATABLE);
    uint32_t remote = port ? mint_remote(
        port, rule->interface_id, 1ULL, rule->method_rights,
        NEVA_REMOTE_FLAG_ALLOW_ASYNC) : NEVA_INVALID_HANDLE;
    uint32_t gpu_remote = NEVA_INVALID_HANDLE;
    if (port && remote && rule->device_class == NEVA_DEVICE_DISPLAY) {
        gpu_remote = mint_remote(
            port, NEVA_DISPLAY_DRIVER_INTERFACE_ID, 2ULL,
            NEVA_GPU_METHODS_MASK, NEVA_REMOTE_FLAG_ALLOW_ASYNC);
        if (!gpu_remote) {
            (void)sys_handle_close(remote);
            (void)sys_handle_close(port);
            return -1;
        }
    }
    if (!port || !remote) {
        if (gpu_remote) (void)sys_handle_close(gpu_remote);
        if (remote) (void)sys_handle_close(remote);
        if (port) (void)sys_handle_close(port);
        return -1;
    }

    uint32_t unit_id = ctx->next_unit_id++;
    uint32_t proc = NEVA_INVALID_HANDLE;
    uint32_t exit_event = NEVA_INVALID_HANDLE;
    uint32_t drv_domain = NEVA_INVALID_HANDLE;
    if (launch_driver_instance(ctx, rule, executable_handle, resource_name,
                               resource_handle, resource_rights, port, unit_id,
                               1U, &proc, &exit_event, &drv_domain) < 0) {
        if (gpu_remote) (void)sys_handle_close(gpu_remote);
        (void)sys_handle_close(remote);
        (void)sys_handle_close(port);
        return -1;
    }

    uint64_t logical_id = 0;
    uint64_t aux_logical_id = 0;
    if (neva_devmgr_register(mgr, rule->name_prefix, rule->device_class,
                             rule->interface_id, rule->capabilities, remote,
                             &logical_id) < 0) {
        (void)sys_rpc(proc, PROCESS_RPC_TERMINATE, 0, 0);
        if (exit_event) (void)sys_handle_close(exit_event);
        (void)sys_handle_close(proc);
        (void)sys_handle_close(drv_domain);
        (void)sys_handle_close(port);
        if (gpu_remote) (void)sys_handle_close(gpu_remote);
        (void)sys_handle_close(remote);
        return -1;
    }
    if (gpu_remote
        && neva_devmgr_register(mgr, "gpu", NEVA_DEVICE_GPU,
                                NEVA_DISPLAY_DRIVER_INTERFACE_ID,
                                NEVA_GPU_CAP_VIRGL_3D | NEVA_GPU_CAP_VENUS,
                                gpu_remote, &aux_logical_id) < 0) {
        (void)sys_handle_close(gpu_remote);
    }

    uint32_t retained_res = sys_handle_dup(
        resource_handle, resource_rights | HANDLE_RIGHT_TRANSFER);
    int tracked = 0;
    if (retained_res && exit_event) {
        for (uint32_t i = 0; i < NEVA_LOGICAL_DEVICE_MAX; i++) {
            if (!ctx->drivers[i].active) {
                ctx->drivers[i] = (DevdManagedDriver){
                    .active = 1U,
                    .is_hardware = is_hardware,
                    .rule = rule,
                    .resource_name = resource_name,
                    .resource_handle = retained_res,
                    .resource_rights = resource_rights,
                    .port = port,
                    .proc = proc,
                    .exit_event = exit_event,
                    .drv_domain = drv_domain,
                    .unit_id = unit_id,
                    .instance_generation = 1U,
                    .restart_count = 0U,
                    .logical_id = logical_id,
                    .aux_logical_id = aux_logical_id,
                };
                tracked = 1;
                break;
            }
        }
    }
    if (!tracked) {
        if (retained_res) (void)sys_handle_close(retained_res);
        if (exit_event) (void)sys_handle_close(exit_event);
        (void)sys_handle_close(proc);
        (void)sys_handle_close(drv_domain);
        (void)sys_handle_close(port);
    }
    return 0;
}

static void restart_crashed_driver(DevdContext* ctx, NevaDevMgr* mgr,
                                   DevdManagedDriver* drv) {
    if (!ctx || !mgr || !drv || !drv->active) return;
    if (drv->exit_event) {
        (void)sys_handle_close(drv->exit_event);
        drv->exit_event = NEVA_INVALID_HANDLE;
    }
    if (drv->proc) {
        (void)sys_handle_close(drv->proc);
        drv->proc = NEVA_INVALID_HANDLE;
    }
    if (drv->drv_domain) {
        (void)sys_handle_close(drv->drv_domain);
        drv->drv_domain = NEVA_INVALID_HANDLE;
    }

    if (drv->restart_count >= DEVD_MAX_RESTARTS) {
        neva_log_kv(NEVA_LOG_ERR, "DEVD: quarantining crash-looping driver ",
                    drv->rule->driver_artifact);
        (void)neva_devmgr_set_state(mgr, drv->logical_id,
                                    NEVA_LDEV_STATE_OFFLINE);
        if (drv->aux_logical_id) {
            (void)neva_devmgr_set_state(mgr, drv->aux_logical_id,
                                        NEVA_LDEV_STATE_OFFLINE);
        }
        if (drv->resource_handle) (void)sys_handle_close(drv->resource_handle);
        if (drv->port) (void)sys_handle_close(drv->port);
        memset(drv, 0, sizeof(*drv));
        return;
    }

    drv->restart_count++;
    drv->instance_generation++;
    neva_log_kv(NEVA_LOG_WARN, "DEVD: restarting exited driver ",
                drv->rule->driver_artifact);
    (void)neva_devmgr_set_state(mgr, drv->logical_id,
                                NEVA_LDEV_STATE_RESETTING);
    if (drv->aux_logical_id) {
        (void)neva_devmgr_set_state(mgr, drv->aux_logical_id,
                                    NEVA_LDEV_STATE_RESETTING);
    }

    if (drv->is_hardware && drv->resource_handle) {
        NevaDeviceInfoV1 dev_info = { 0 };
        if ((NevaStatus)(int64_t)sys_rpc(
                drv->resource_handle, DEVICE_RPC_QUERY,
                (uint64_t)(uintptr_t)&dev_info, sizeof(dev_info))
            == NEVA_STATUS_OK
            && (dev_info.flags & NEVA_DEVICE_FLAG_RESETTABLE) != 0U) {
            NevaDeviceResetV1 reset = {
                .magic = NEVA_DEVICE_RESET_MAGIC,
                .version = NEVA_DEVICE_ABI_VERSION,
                .size = sizeof(reset),
                .expected_reset_generation = dev_info.reset_generation,
            };
            (void)sys_rpc(drv->resource_handle, DEVICE_RPC_RESET,
                          (uint64_t)(uintptr_t)&reset, sizeof(reset));
        }
    }

    int64_t exec_handle = (int64_t)sys_rpc(
        ctx->bundle, BOOT_BUNDLE_RPC_OPEN_EXECUTABLE,
        (uint64_t)(uintptr_t)drv->rule->driver_artifact,
        str_len(drv->rule->driver_artifact));
    int ok = 0;
    if (exec_handle > 0 && exec_handle <= UINT32_MAX) {
        ok = launch_driver_instance(
                 ctx, drv->rule, (uint32_t)exec_handle, drv->resource_name,
                 drv->resource_handle, drv->resource_rights, drv->port,
                 drv->unit_id, drv->instance_generation, &drv->proc,
                 &drv->exit_event, &drv->drv_domain)
            == 0;
        (void)sys_handle_close((uint32_t)exec_handle);
    }
    if (ok) {
        (void)neva_devmgr_set_state(mgr, drv->logical_id,
                                    NEVA_LDEV_STATE_ONLINE);
        if (drv->aux_logical_id) {
            (void)neva_devmgr_set_state(mgr, drv->aux_logical_id,
                                        NEVA_LDEV_STATE_ONLINE);
        }
        neva_log_kv(NEVA_LOG_OK, "DEVD: driver recovered ",
                    drv->rule->driver_artifact);
    } else {
        (void)neva_devmgr_set_state(mgr, drv->logical_id,
                                    NEVA_LDEV_STATE_OFFLINE);
        if (drv->aux_logical_id) {
            (void)neva_devmgr_set_state(mgr, drv->aux_logical_id,
                                        NEVA_LDEV_STATE_OFFLINE);
        }
        if (drv->resource_handle) (void)sys_handle_close(drv->resource_handle);
        if (drv->port) (void)sys_handle_close(drv->port);
        memset(drv, 0, sizeof(*drv));
    }
}

static void supervise_drivers(DevdContext* ctx, NevaDevMgr* mgr) {
    if (!ctx || !mgr) return;
    for (uint32_t i = 0; i < NEVA_LOGICAL_DEVICE_MAX; i++) {
        DevdManagedDriver* drv = &ctx->drivers[i];
        if (!drv->active || !drv->exit_event) continue;
        if (sys_event_wait(drv->exit_event, 0, EVENT_WAIT_NONBLOCK)
            == NEVA_STATUS_OK) {
            restart_crashed_driver(ctx, mgr, drv);
        }
    }
}

static void probe_hardware_devices(DevdContext* ctx, NevaDevMgr* mgr) {
    NevaDeviceCatalogInfoV1 cat_info;
    if ((NevaStatus)(int64_t)sys_rpc(
            ctx->devices, DEVICE_CATALOG_RPC_QUERY,
            (uint64_t)(uintptr_t)&cat_info, sizeof(cat_info))
        != NEVA_STATUS_OK) {
        return;
    }
    struct {
        NevaDeviceCatalogListV1 header;
        NevaDeviceCatalogEntryV1 entries[NEVA_DEVICE_CATALOG_MAX];
    } listing = {
        .header = {
            .magic = NEVA_DEVICE_CATALOG_LIST_MAGIC,
            .version = NEVA_DEVICE_ABI_VERSION,
            .size = sizeof(NevaDeviceCatalogListV1),
            .expected_generation = cat_info.generation,
            .entry_capacity = NEVA_DEVICE_CATALOG_MAX,
        },
    };
    if ((NevaStatus)(int64_t)sys_rpc(
            ctx->devices, DEVICE_CATALOG_RPC_LIST,
            (uint64_t)(uintptr_t)&listing, sizeof(listing)) != NEVA_STATUS_OK) {
        return;
    }

    for (uint16_t i = 0; i < listing.header.entry_count; i++) {
        const NevaDeviceCatalogEntryV1* entry = &listing.entries[i];
        const NevaDriverMatchRule* rule = neva_devd_match_hardware(
            entry->vendor_id, entry->hardware_id, entry->device_class);
        if (!rule) continue;

        int64_t exec_handle = (int64_t)sys_rpc(
            ctx->bundle, BOOT_BUNDLE_RPC_OPEN_EXECUTABLE,
            (uint64_t)(uintptr_t)rule->driver_artifact,
            str_len(rule->driver_artifact));
        if (exec_handle <= 0 || exec_handle > UINT32_MAX) continue;

        NevaDeviceCatalogOpenV1 open_req = {
            .magic = NEVA_DEVICE_CATALOG_OPEN_MAGIC,
            .version = NEVA_DEVICE_ABI_VERSION,
            .size = sizeof(open_req),
            .expected_device_id = entry->device_id,
            .expected_generation = cat_info.generation,
            .entry_index = i,
            .requested_rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
                | HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_ADMIN
                | HANDLE_RIGHT_TRANSFER,
        };
        int64_t dev_handle = (int64_t)sys_rpc(
            ctx->devices, DEVICE_CATALOG_RPC_OPEN,
            (uint64_t)(uintptr_t)&open_req, sizeof(open_req));
        if (dev_handle > 0 && dev_handle <= UINT32_MAX) {
            (void)spawn_driver(
                ctx, mgr, rule, (uint32_t)exec_handle, "device",
                (uint32_t)dev_handle,
                HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC
                    | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_ADMIN,
                1U);
            (void)sys_handle_close((uint32_t)dev_handle);
        }
        (void)sys_handle_close((uint32_t)exec_handle);
    }
}

static void probe_ram_disk(DevdContext* ctx, NevaDevMgr* mgr) {
    const NevaDriverMatchRule* rule = neva_devd_ram_disk_rule();
    int64_t exec_handle = (int64_t)sys_rpc(
        ctx->bundle, BOOT_BUNDLE_RPC_OPEN_EXECUTABLE,
        (uint64_t)(uintptr_t)rule->driver_artifact,
        str_len(rule->driver_artifact));
    if (exec_handle <= 0 || exec_handle > UINT32_MAX) return;

    const char img_name[] = "rootfs.img";
    int64_t img_handle = (int64_t)sys_rpc(
        ctx->bundle, BOOT_BUNDLE_RPC_OPEN_DATA,
        (uint64_t)(uintptr_t)img_name, sizeof(img_name) - 1U);
    if (img_handle > 0 && img_handle <= UINT32_MAX) {
        (void)spawn_driver(ctx, mgr, rule, (uint32_t)exec_handle, "image",
                           (uint32_t)img_handle,
                           HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC, 0U);
        (void)sys_handle_close((uint32_t)img_handle);
    }
    (void)sys_handle_close((uint32_t)exec_handle);
}

void main(void) {
    DevdContext ctx = {
        .factory = startup_handle("factory", NEVA_OBJECT_TYPE_PROCESS_FACTORY),
        .bundle = startup_handle("bundle", NEVA_OBJECT_TYPE_BOOT_BUNDLE),
        .devices = startup_handle("devices", NEVA_OBJECT_TYPE_DEVICE_CATALOG),
        .console = startup_handle("console", 0),
        .system = startup_handle("system", 0),
        .domain = startup_handle("domain", NEVA_OBJECT_TYPE_SERVICE_DOMAIN),
        .next_unit_id = 100U,
    };
    if (!ctx.factory || !ctx.bundle || !ctx.devices || !ctx.console
        || !ctx.system || !ctx.domain) {
        sys_exit(1);
    }
    ctx.control_port = create_port(ctx.factory, INITD_CONTROL_INTERFACE, 0);
    ctx.control_remote = ctx.control_port ? mint_remote(
        ctx.control_port, INITD_CONTROL_INTERFACE, 1ULL,
        1U << (INITD_CONTROL_READY - 1U), 0) : NEVA_INVALID_HANDLE;
    if (!ctx.control_port || !ctx.control_remote) sys_exit(1);

    NevaServicePortBindV1 bind = {
        .magic = NEVA_SERVICE_BIND_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(bind),
        .expected_generation = 1,
        .domain_handle = ctx.domain,
    };
    int64_t control_binding = (int64_t)sys_rpc(
        ctx.control_port, SERVICE_PORT_RPC_BIND,
        (uint64_t)(uintptr_t)&bind, sizeof(bind));
    if (control_binding <= 0 || control_binding > UINT32_MAX) sys_exit(1);
    ctx.control_binding = (uint32_t)control_binding;

    NevaDevMgr mgr;
    neva_devmgr_init(&mgr, NULL);
    probe_hardware_devices(&ctx, &mgr);
    probe_ram_disk(&ctx, &mgr);

    uint32_t binding = neva_activation_bind();
    if (!binding) sys_exit(1);
    neva_log_ok("DEVD: logical device manager ready");

    while (1) {
        supervise_drivers(&ctx, &mgr);
        uint64_t now_ms = sys_rpc(ctx.system, SYSTEM_RPC_UPTIME, 0, 0);
        uint64_t deadline = (now_ms + DEVD_SUPERVISE_POLL_MS) * 1000000ULL;
        NevaServiceInvocation call = sys_service_recv(binding, deadline);
        if (call.status == NEVA_STATUS_WOULD_BLOCK
            || call.status == NEVA_STATUS_TIMED_OUT) {
            continue;
        }
        if (call.status != NEVA_STATUS_OK) sys_exit(1);
        uint32_t reply_handle = NEVA_INVALID_HANDLE;
        NevaStatus status = neva_devmgr_serve_call(&mgr, &call, &reply_handle);
        if (sys_service_reply(binding, call.invocation,
                              (uint64_t)(int64_t)status, reply_handle)
            != NEVA_STATUS_OK) {
            if (reply_handle) (void)sys_handle_close(reply_handle);
        }
    }
}
