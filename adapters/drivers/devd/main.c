#include "devd_core.h"

#define INITD_CONTROL_INTERFACE 0x4E455641494E4954ULL
#define INITD_CONTROL_READY 1U
#define DEVD_MAX_RESTARTS 5U
#define DEVD_SUPERVISE_POLL_MS 250ULL
#define DEVD_READY_TIMEOUT_NS (5000ULL * 1000000ULL)
#define DEVD_READY_STEP_NS (50ULL * 1000000ULL)

typedef enum {
    DEVD_PENDING_EMPTY = 0,
    DEVD_PENDING_QUEUED = 1,
    DEVD_PENDING_LAUNCHED = 2,
    DEVD_PENDING_READY = 3,
    DEVD_PENDING_FAILED = 4,
} DevdPendingState;

typedef struct {
    DevdPendingState state;
    uint8_t is_hardware;
    const NevaDriverMatchRule* rule;
    const char* resource_name;
    uint32_t exec_handle;
    uint32_t resource_handle;
    uint32_t resource_rights;
    uint32_t port;
    uint32_t remote;
    uint32_t gpu_remote;
    uint32_t proc;
    uint32_t exit_event;
    uint32_t drv_domain;
    uint32_t unit_id;
    uint32_t expected_pid;
    uint64_t deadline_ns;
} DevdPendingLaunch;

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
    uint32_t wake_event;
    uint32_t sup_resume_event;
    uint32_t sup_needed;
    uint32_t sup_thread_started;
    uint32_t sup_handle_count;
    uint32_t sup_handles[NEVA_LOGICAL_DEVICE_MAX];
    DevdManagedDriver drivers[NEVA_LOGICAL_DEVICE_MAX];
} DevdContext;

static DevdContext g_devd_ctx;
static uint8_t g_sup_stack[8192] __attribute__((aligned(16)));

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
                            uint32_t flags, uint16_t queue_limit,
                            uint16_t inflight_limit) {
    if (queue_limit == 0U || queue_limit > NEVA_SERVICE_QUEUE_MAX) {
        queue_limit = NEVA_SERVICE_QUEUE_MAX;
    }
    if (inflight_limit == 0U || inflight_limit > NEVA_SERVICE_INFLIGHT_MAX) {
        inflight_limit = NEVA_SERVICE_INFLIGHT_MAX;
    }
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
        .queue_limit = queue_limit,
        .inflight_limit = inflight_limit,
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

static uint64_t devd_now_ns(const DevdContext* ctx) {
    return sys_rpc(ctx->system, SYSTEM_RPC_UPTIME, 0, 0) * 1000000ULL;
}

static int proc_has_exited(uint32_t proc, uint32_t exit_event) {
    if (exit_event != NEVA_INVALID_HANDLE
        && sys_event_wait(exit_event, 0, EVENT_WAIT_NONBLOCK)
            == NEVA_STATUS_OK) {
        return 1;
    }
    if (proc == NEVA_INVALID_HANDLE) return 1;
    NevaProcessInfoV1 info = { 0 };
    NevaStatus st = (NevaStatus)(int64_t)sys_rpc(
        proc, PROCESS_RPC_QUERY,
        (uint64_t)(uintptr_t)&info, sizeof(info));
    return (st != NEVA_STATUS_OK || info.state == NEVA_PROCESS_EXITED) ? 1 : 0;
}

static int wait_driver_ready(const DevdContext* ctx, uint32_t unit_id,
                             uint32_t expected_pid, uint32_t proc,
                             uint32_t exit_event) {
    uint64_t deadline = devd_now_ns(ctx) + DEVD_READY_TIMEOUT_NS;
    while (1) {
        uint64_t now = devd_now_ns(ctx);
        if (now >= deadline) return -1;
        uint64_t step = now + DEVD_READY_STEP_NS;
        if (step > deadline) step = deadline;
        NevaServiceInvocation call = sys_service_recv(
            ctx->control_binding, step);
        if (call.status == NEVA_STATUS_TIMED_OUT
            || call.status == NEVA_STATUS_WOULD_BLOCK) {
            if (proc_has_exited(proc, exit_event)) return -1;
            continue;
        }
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

static int spawn_driver_process(DevdContext* ctx,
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
                                uint32_t* domain_out,
                                uint32_t* expected_pid_out) {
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
    int64_t exit_event = (int64_t)sys_rpc(
        (uint32_t)proc, PROCESS_RPC_DUP_EXIT_EVENT, 0, 0);
    *proc_out = (uint32_t)proc;
    *exit_event_out = (exit_event > 0 && exit_event <= UINT32_MAX)
        ? (uint32_t)exit_event : NEVA_INVALID_HANDLE;
    *domain_out = (uint32_t)drv_domain;
    if (expected_pid_out) *expected_pid_out = expected_pid;
    return 0;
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
    uint32_t proc = NEVA_INVALID_HANDLE;
    uint32_t exit_event = NEVA_INVALID_HANDLE;
    uint32_t drv_domain = NEVA_INVALID_HANDLE;
    uint32_t expected_pid = 0U;
    if (spawn_driver_process(ctx, rule, executable_handle, resource_name,
                             resource_handle, resource_rights, port, unit_id,
                             instance_generation, &proc, &exit_event,
                             &drv_domain, &expected_pid) < 0) {
        return -1;
    }

    if (wait_driver_ready(ctx, unit_id, expected_pid, proc, exit_event) < 0) {
        (void)sys_rpc(proc, PROCESS_RPC_TERMINATE, 0, 0);
        if (exit_event) (void)sys_handle_close(exit_event);
        (void)sys_handle_close(proc);
        (void)sys_handle_close(drv_domain);
        return -1;
    }

    *proc_out = proc;
    *exit_event_out = exit_event;
    *domain_out = drv_domain;
    return 0;
}

static int register_and_track_driver(DevdContext* ctx, NevaDevMgr* mgr,
                                     const NevaDriverMatchRule* rule,
                                     const char* resource_name,
                                     uint32_t resource_handle,
                                     uint32_t resource_rights,
                                     uint8_t is_hardware,
                                     uint32_t port, uint32_t remote,
                                     uint32_t gpu_remote, uint32_t unit_id,
                                     uint32_t proc, uint32_t exit_event,
                                     uint32_t drv_domain) {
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

static int spawn_driver(DevdContext* ctx, NevaDevMgr* mgr,
                        const NevaDriverMatchRule* rule,
                        uint32_t executable_handle,
                        const char* resource_name,
                        uint32_t resource_handle,
                        uint32_t resource_rights,
                        uint8_t is_hardware) {
    uint32_t port = create_port(ctx->factory, rule->interface_id,
                                NEVA_SERVICE_PORT_FLAG_ACTIVATABLE,
                                rule->queue_limit, rule->inflight_limit);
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

    return register_and_track_driver(ctx, mgr, rule, resource_name,
                                     resource_handle, resource_rights,
                                     is_hardware, port, remote, gpu_remote,
                                     unit_id, proc, exit_event, drv_domain);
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
        if (proc_has_exited(drv->proc, drv->exit_event)) {
            restart_crashed_driver(ctx, mgr, drv);
        }
    }
}

static void cleanup_pending_launch(DevdPendingLaunch* item, int terminate) {
    if (!item) return;
    if (terminate && item->proc) {
        (void)sys_rpc(item->proc, PROCESS_RPC_TERMINATE, 0, 0);
    }
    if (item->exec_handle) (void)sys_handle_close(item->exec_handle);
    if (item->exit_event) (void)sys_handle_close(item->exit_event);
    if (item->proc) (void)sys_handle_close(item->proc);
    if (item->drv_domain) (void)sys_handle_close(item->drv_domain);
    if (item->gpu_remote) (void)sys_handle_close(item->gpu_remote);
    if (item->remote) (void)sys_handle_close(item->remote);
    if (item->port) (void)sys_handle_close(item->port);
    if (item->resource_handle) (void)sys_handle_close(item->resource_handle);
    memset(item, 0, sizeof(*item));
    item->state = DEVD_PENDING_FAILED;
}

static int queue_pending_driver(DevdContext* ctx,
                                DevdPendingLaunch* out,
                                const NevaDriverMatchRule* rule,
                                uint32_t exec_handle,
                                const char* resource_name,
                                uint32_t resource_handle,
                                uint32_t resource_rights,
                                uint8_t is_hardware) {
    uint32_t port = create_port(ctx->factory, rule->interface_id,
                                NEVA_SERVICE_PORT_FLAG_ACTIVATABLE,
                                rule->queue_limit, rule->inflight_limit);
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

    *out = (DevdPendingLaunch){
        .state = DEVD_PENDING_QUEUED,
        .is_hardware = is_hardware,
        .rule = rule,
        .resource_name = resource_name,
        .exec_handle = exec_handle,
        .resource_handle = resource_handle,
        .resource_rights = resource_rights,
        .port = port,
        .remote = remote,
        .gpu_remote = gpu_remote,
        .unit_id = ctx->next_unit_id++,
    };
    return 0;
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

static void probe_all_drivers(DevdContext* ctx, NevaDevMgr* mgr) {
    DevdPendingLaunch pending[NEVA_LOGICAL_DEVICE_MAX];
    memset(pending, 0, sizeof(pending));
    uint32_t pending_count = 0U;
    int has_hw_block = 0;

    NevaDeviceCatalogInfoV1 cat_info;
    if ((NevaStatus)(int64_t)sys_rpc(
            ctx->devices, DEVICE_CATALOG_RPC_QUERY,
            (uint64_t)(uintptr_t)&cat_info, sizeof(cat_info))
        == NEVA_STATUS_OK) {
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
                (uint64_t)(uintptr_t)&listing, sizeof(listing))
            == NEVA_STATUS_OK) {
            for (uint16_t i = 0;
                 i < listing.header.entry_count
                 && pending_count < NEVA_LOGICAL_DEVICE_MAX;
                 i++) {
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
                        | HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT
                        | HANDLE_RIGHT_ADMIN | HANDLE_RIGHT_TRANSFER,
                };
                int64_t dev_handle = (int64_t)sys_rpc(
                    ctx->devices, DEVICE_CATALOG_RPC_OPEN,
                    (uint64_t)(uintptr_t)&open_req, sizeof(open_req));
                if (dev_handle <= 0 || dev_handle > UINT32_MAX) {
                    (void)sys_handle_close((uint32_t)exec_handle);
                    continue;
                }
                if (queue_pending_driver(
                        ctx, &pending[pending_count], rule,
                        (uint32_t)exec_handle, "device", (uint32_t)dev_handle,
                        HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
                            | HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT
                            | HANDLE_RIGHT_ADMIN,
                        1U) == 0) {
                    if (rule->device_class == NEVA_DEVICE_BLOCK) {
                        has_hw_block = 1;
                    }
                    pending_count++;
                } else {
                    (void)sys_handle_close((uint32_t)dev_handle);
                    (void)sys_handle_close((uint32_t)exec_handle);
                }
            }
        }
    }

    // Only include drv-ram-blk in the parallel boot batch when no real hardware
    // block device is present; avoids copying rootfs.img on disk boots.
    if (!has_hw_block && pending_count < NEVA_LOGICAL_DEVICE_MAX) {
        const NevaDriverMatchRule* ram_rule = neva_devd_ram_disk_rule();
        int64_t exec_handle = (int64_t)sys_rpc(
            ctx->bundle, BOOT_BUNDLE_RPC_OPEN_EXECUTABLE,
            (uint64_t)(uintptr_t)ram_rule->driver_artifact,
            str_len(ram_rule->driver_artifact));
        if (exec_handle > 0 && exec_handle <= UINT32_MAX) {
            const char img_name[] = "rootfs.img";
            int64_t img_handle = (int64_t)sys_rpc(
                ctx->bundle, BOOT_BUNDLE_RPC_OPEN_DATA,
                (uint64_t)(uintptr_t)img_name, sizeof(img_name) - 1U);
            if (img_handle > 0 && img_handle <= UINT32_MAX) {
                if (queue_pending_driver(
                        ctx, &pending[pending_count], ram_rule,
                        (uint32_t)exec_handle, "image", (uint32_t)img_handle,
                        HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC, 0U) == 0) {
                    pending_count++;
                } else {
                    (void)sys_handle_close((uint32_t)img_handle);
                    (void)sys_handle_close((uint32_t)exec_handle);
                }
            } else {
                (void)sys_handle_close((uint32_t)exec_handle);
            }
        }
    }

    // Launch independent drivers concurrently in a sliding window capped to
    // NEVA_SERVICE_QUEUE_MAX so control_port never overflows on ready calls.
    uint32_t next_spawn = 0U;
    uint32_t inflight = 0U;
    while (next_spawn < pending_count || inflight > 0U) {
        while (next_spawn < pending_count
               && inflight < NEVA_SERVICE_QUEUE_MAX) {
            DevdPendingLaunch* item = &pending[next_spawn++];
            if (item->state != DEVD_PENDING_QUEUED) continue;
            int rc = spawn_driver_process(
                ctx, item->rule, item->exec_handle, item->resource_name,
                item->resource_handle, item->resource_rights, item->port,
                item->unit_id, 1U, &item->proc, &item->exit_event,
                &item->drv_domain, &item->expected_pid);
            (void)sys_handle_close(item->exec_handle);
            item->exec_handle = NEVA_INVALID_HANDLE;
            if (rc == 0) {
                item->deadline_ns = devd_now_ns(ctx) + DEVD_READY_TIMEOUT_NS;
                item->state = DEVD_PENDING_LAUNCHED;
                inflight++;
            } else {
                cleanup_pending_launch(item, 0);
            }
        }
        if (inflight == 0U) break;

        uint64_t now = devd_now_ns(ctx);
        uint64_t step = now + DEVD_READY_STEP_NS;
        for (uint32_t i = 0U; i < pending_count; i++) {
            if (pending[i].state == DEVD_PENDING_LAUNCHED
                && pending[i].deadline_ns < step) {
                step = pending[i].deadline_ns;
            }
        }
        NevaServiceInvocation call = sys_service_recv(
            ctx->control_binding, step);
        if (call.status == NEVA_STATUS_OK) {
            DevdPendingLaunch* matched = NULL;
            if (call.method == INITD_CONTROL_READY) {
                for (uint32_t i = 0U; i < pending_count; i++) {
                    DevdPendingLaunch* cand = &pending[i];
                    if (cand->state == DEVD_PENDING_LAUNCHED
                        && cand->unit_id == call.arg0
                        && (cand->expected_pid == 0U
                            || call.caller_pid == cand->expected_pid)) {
                        matched = cand;
                        break;
                    }
                }
            }
            NevaStatus reply = matched ? NEVA_STATUS_OK
                                       : NEVA_STATUS_ACCESS_DENIED;
            (void)sys_service_reply(ctx->control_binding, call.invocation,
                                    (uint64_t)(int64_t)reply, 0);
            if (matched) {
                matched->state = DEVD_PENDING_READY;
                inflight--;
            }
            continue;
        }
        if (call.status == NEVA_STATUS_TIMED_OUT
            || call.status == NEVA_STATUS_WOULD_BLOCK) {
            uint64_t check_now = devd_now_ns(ctx);
            for (uint32_t i = 0U; i < pending_count; i++) {
                DevdPendingLaunch* cand = &pending[i];
                if (cand->state != DEVD_PENDING_LAUNCHED) continue;
                if (check_now >= cand->deadline_ns
                    || proc_has_exited(cand->proc, cand->exit_event)) {
                    cleanup_pending_launch(cand, 1);
                    inflight--;
                }
            }
            continue;
        }
        for (uint32_t i = 0U; i < pending_count; i++) {
            if (pending[i].state == DEVD_PENDING_LAUNCHED) {
                cleanup_pending_launch(&pending[i], 1);
                inflight--;
            }
        }
        break;
    }

    // Register ready drivers in exact deterministic catalog order so logical
    // names (blk0, input0, disp0, ...) remain stable regardless of startup race.
    int hw_block_ready = 0;
    for (uint32_t i = 0U; i < pending_count; i++) {
        DevdPendingLaunch* item = &pending[i];
        if (item->state != DEVD_PENDING_READY) {
            if (item->state == DEVD_PENDING_QUEUED) {
                cleanup_pending_launch(item, 0);
            }
            continue;
        }
        int reg_ok = register_and_track_driver(
            ctx, mgr, item->rule, item->resource_name, item->resource_handle,
            item->resource_rights, item->is_hardware, item->port, item->remote,
            item->gpu_remote, item->unit_id, item->proc, item->exit_event,
            item->drv_domain) == 0;
        (void)sys_handle_close(item->resource_handle);
        if (reg_ok && item->is_hardware
            && item->rule->device_class == NEVA_DEVICE_BLOCK) {
            hw_block_ready = 1;
        }
    }

    // Fall back to RAM disk if a hardware block device was discovered but failed
    // to initialize.
    if (has_hw_block && !hw_block_ready) {
        probe_ram_disk(ctx, mgr);
    }
}

static void rebuild_sup_handles(DevdContext* ctx) {
    uint32_t count = 0U;
    for (uint32_t i = 0U; i < NEVA_LOGICAL_DEVICE_MAX; i++) {
        if (ctx->drivers[i].active && ctx->drivers[i].exit_event) {
            ctx->sup_handles[count++] = ctx->drivers[i].exit_event;
        }
    }
    __atomic_store_n(&ctx->sup_handle_count, count, __ATOMIC_RELEASE);
}

static void devd_supervise_thread(uint64_t arg) {
    DevdContext* ctx = (DevdContext*)(uintptr_t)arg;
    for (;;) {
        uint32_t count = __atomic_load_n(&ctx->sup_handle_count,
                                         __ATOMIC_ACQUIRE);
        if (count == 0U) {
            NevaStatus st = sys_event_wait(
                ctx->sup_resume_event, NEVA_DEADLINE_INFINITE, 0);
            if (st != NEVA_STATUS_OK && st != NEVA_STATUS_INTERRUPTED
                && st != NEVA_STATUS_WOULD_BLOCK) {
                break;
            }
            continue;
        }
        NevaStatus st = sys_event_wait_any(
            ctx->sup_handles, count, NEVA_DEADLINE_INFINITE, 0);
        if (st == NEVA_STATUS_OK || st == NEVA_STATUS_BAD_HANDLE) {
            __atomic_store_n(&ctx->sup_needed, 1U, __ATOMIC_RELEASE);
            (void)sys_event_signal(ctx->wake_event, 1);
            NevaStatus wst = sys_event_wait(
                ctx->sup_resume_event, NEVA_DEADLINE_INFINITE, 0);
            if (wst != NEVA_STATUS_OK && wst != NEVA_STATUS_INTERRUPTED
                && wst != NEVA_STATUS_WOULD_BLOCK) {
                break;
            }
        } else if (st != NEVA_STATUS_INTERRUPTED
                   && st != NEVA_STATUS_WOULD_BLOCK) {
            break;
        }
    }
    sys_thread_exit(0, 0, 0);
}

static uint32_t bind_activation_with_event(uint32_t domain,
                                           uint32_t receive_event) {
    uint32_t port = startup_handle("activation", NEVA_OBJECT_TYPE_SERVICE_PORT);
    NevaServicePortInfoV1 info;
    if (!port || !domain
        || (NevaStatus)(int64_t)sys_rpc(
               port, SERVICE_PORT_RPC_QUERY,
               (uint64_t)(uintptr_t)&info, sizeof(info)) != NEVA_STATUS_OK) {
        return NEVA_INVALID_HANDLE;
    }
    NevaServicePortBindV1 bind = {
        .magic = NEVA_SERVICE_BIND_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(bind),
        .expected_generation = info.generation,
        .domain_handle = domain,
        .receive_event_handle = receive_event,
    };
    int64_t result = (int64_t)sys_rpc(
        port, SERVICE_PORT_RPC_BIND, (uint64_t)(uintptr_t)&bind, sizeof(bind));
    return result > 0 && result <= UINT32_MAX ? (uint32_t)result
                                              : NEVA_INVALID_HANDLE;
}

void main(void) {
    DevdContext* ctx = &g_devd_ctx;
    *ctx = (DevdContext){
        .factory = startup_handle("factory", NEVA_OBJECT_TYPE_PROCESS_FACTORY),
        .bundle = startup_handle("bundle", NEVA_OBJECT_TYPE_BOOT_BUNDLE),
        .devices = startup_handle("devices", NEVA_OBJECT_TYPE_DEVICE_CATALOG),
        .console = startup_handle("console", 0),
        .system = startup_handle("system", 0),
        .domain = startup_handle("domain", NEVA_OBJECT_TYPE_SERVICE_DOMAIN),
        .next_unit_id = 100U,
    };
    if (!ctx->factory || !ctx->bundle || !ctx->devices || !ctx->console
        || !ctx->system || !ctx->domain) {
        sys_exit(1);
    }
    ctx->control_port = create_port(
        ctx->factory, INITD_CONTROL_INTERFACE, 0,
        NEVA_SERVICE_QUEUE_MAX, NEVA_SERVICE_INFLIGHT_MAX);
    ctx->control_remote = ctx->control_port ? mint_remote(
        ctx->control_port, INITD_CONTROL_INTERFACE, 1ULL,
        1U << (INITD_CONTROL_READY - 1U), 0) : NEVA_INVALID_HANDLE;
    if (!ctx->control_port || !ctx->control_remote) sys_exit(1);

    NevaServicePortBindV1 bind = {
        .magic = NEVA_SERVICE_BIND_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(bind),
        .expected_generation = 1,
        .domain_handle = ctx->domain,
    };
    int64_t control_binding = (int64_t)sys_rpc(
        ctx->control_port, SERVICE_PORT_RPC_BIND,
        (uint64_t)(uintptr_t)&bind, sizeof(bind));
    if (control_binding <= 0 || control_binding > UINT32_MAX) sys_exit(1);
    ctx->control_binding = (uint32_t)control_binding;

    NevaDevMgr mgr;
    neva_devmgr_init(&mgr, NULL);
    probe_all_drivers(ctx, &mgr);

    int64_t wake_ev = sys_event_create(0, 1);
    int64_t resume_ev = sys_event_create(0, 1);
    uint32_t binding = NEVA_INVALID_HANDLE;
    if (wake_ev > 0 && wake_ev <= UINT32_MAX
        && resume_ev > 0 && resume_ev <= UINT32_MAX) {
        ctx->wake_event = (uint32_t)wake_ev;
        ctx->sup_resume_event = (uint32_t)resume_ev;
        binding = bind_activation_with_event(ctx->domain, ctx->wake_event);
        if (binding) {
            rebuild_sup_handles(ctx);
            NevaThreadCreateV1 sup_req = {
                .magic = NEVA_THREAD_CREATE_MAGIC,
                .version = NEVA_THREAD_CREATE_VERSION,
                .size = sizeof(sup_req),
                .entry = (uint64_t)(uintptr_t)devd_supervise_thread,
                .stack = (uint64_t)(uintptr_t)(g_sup_stack + sizeof(g_sup_stack)),
                .arg = (uint64_t)(uintptr_t)ctx,
            };
            if (sys_thread_create(&sup_req) > 0) {
                ctx->sup_thread_started = 1U;
            }
        }
    }
    if (!binding) binding = neva_activation_bind();
    if (!binding) sys_exit(1);
    neva_log_ok("DEVD: logical device manager ready");

    while (1) {
        NevaServiceInvocation call;
        if (ctx->sup_thread_started) {
            if (__atomic_load_n(&ctx->sup_needed, __ATOMIC_ACQUIRE) != 0U) {
                __atomic_store_n(&ctx->sup_needed, 0U, __ATOMIC_RELEASE);
                supervise_drivers(ctx, &mgr);
                rebuild_sup_handles(ctx);
                (void)sys_event_signal(ctx->sup_resume_event, 1);
            }
            call = sys_service_recv_or_wake(binding, NEVA_DEADLINE_INFINITE);
            if (call.status == NEVA_STATUS_WOULD_BLOCK
                || call.status == NEVA_STATUS_TIMED_OUT
                || call.status == NEVA_STATUS_CANCELLED) {
                continue;
            }
        } else {
            supervise_drivers(ctx, &mgr);
            uint64_t now_ms = sys_rpc(ctx->system, SYSTEM_RPC_UPTIME, 0, 0);
            uint64_t deadline = (now_ms + DEVD_SUPERVISE_POLL_MS) * 1000000ULL;
            call = sys_service_recv(binding, deadline);
            if (call.status == NEVA_STATUS_WOULD_BLOCK
                || call.status == NEVA_STATUS_TIMED_OUT) {
                continue;
            }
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
