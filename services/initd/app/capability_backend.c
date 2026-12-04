#include "capability_backend.h"

#include "libneva.h"
#include "block_service.h"
#include "device_service.h"
#include "filesystem_service.h"
#include "named.h"
#include "tty.h"

#define INITD_CONTROL_READY 1U
#define INITD_CONTROL_WATCHDOG 2U
#define INITD_CONTROL_INTERFACE 0x494E495444435452ULL

static int unit_executable_is(const InitManifest* manifest, uint16_t unit,
                              const char* expected) {
    return unit < manifest->unit_count
        && manifest->units[unit].kind == INIT_UNIT_SERVICE
        && init_manifest_string_equals(
               manifest, manifest->units[unit].executable, expected);
}

static int unit_name_is(const InitManifest* manifest, uint16_t unit,
                        const char* expected) {
    return unit < manifest->unit_count
        && init_manifest_string_equals(
               manifest, manifest->units[unit].name, expected);
}

static uint32_t startup_handle(const char* name, uint32_t type) {
    NevaStartupHandleV1 record;
    if (neva_startup_find(name, &record) != NEVA_STATUS_OK
        || (type != 0 && record.object_type != type)) {
        return NEVA_INVALID_HANDLE;
    }
    return record.handle;
}

static uint32_t create_domain(uint32_t factory, uint32_t flags,
                              uint32_t max_processes) {
    NevaDomainLimitsV1 limits = {
        .magic = NEVA_DOMAIN_LIMITS_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(limits),
        .flags = flags,
        .max_processes = max_processes,
        // Slot zero is invalid; the process table exposes 63 usable tokens.
        // Driver domains need room for one typed resource set per device.
        .max_handles = 63,
        .max_reserved_pages = VM_LIMIT_RESERVED_PAGES,
        .max_committed_private_pages = VM_LIMIT_COMMITTED_PRIVATE_PAGES,
        .max_resident_pages = VM_LIMIT_RESIDENT_PAGES,
        .max_shared_mapped_pages = VM_LIMIT_SHARED_MAPPED_PAGES,
        .max_pinned_pages = VM_LIMIT_PINNED_PAGES,
    };
    int64_t result = sys_factory_create_domain(factory, &limits);
    return result > 0 && result <= UINT32_MAX ? (uint32_t)result : 0;
}

static uint32_t create_port(uint32_t factory, uint64_t interface_id,
                            uint32_t flags, uint16_t queue_limit,
                            uint16_t inflight_limit) {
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

static uint32_t create_user_factory(uint32_t factory) {
    NevaUserFactoryCreateV1 create = {
        .magic = NEVA_USER_FACTORY_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(create),
        .max_domains = 1,
        .max_ports = 1,
        .domain_ceiling = {
            .magic = NEVA_DOMAIN_LIMITS_MAGIC,
            .version = NEVA_SERVICE_ABI_VERSION,
            .size = sizeof(NevaDomainLimitsV1),
            .max_processes = 16,
            .max_handles = 256,
            .max_reserved_pages = 16384,
            .max_committed_private_pages = 2048,
            .max_resident_pages = 4096,
            .max_shared_mapped_pages = 512,
            .max_pinned_pages = 128,
        },
    };
    int64_t result = sys_factory_derive_user(factory, &create);
    return result > 0 && result <= UINT32_MAX ? (uint32_t)result : 0;
}

static uint32_t mint_remote(uint32_t port, uint64_t interface_id,
                            uint32_t methods, uint32_t flags) {
    NevaRemoteMintV1 mint = {
        .magic = NEVA_REMOTE_MINT_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(mint),
        .rights = methods,
        .flags = flags,
        .interface_id = interface_id,
    };
    int64_t result = (int64_t)sys_rpc(
        port, SERVICE_PORT_RPC_MINT_REMOTE,
        (uint64_t)(uintptr_t)&mint, sizeof(mint));
    return result > 0 && result <= UINT32_MAX ? (uint32_t)result
                                              : NEVA_INVALID_HANDLE;
}

static uint32_t mint_remote_v2(uint32_t port, uint32_t object_type,
                               uint64_t interface_id, uint64_t object_id,
                               uint32_t methods, uint32_t flags) {
    NevaRemoteMintV2 mint = {
        .magic = NEVA_REMOTE_MINT_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(mint),
        .rights = methods,
        .flags = flags,
        .object_type = object_type,
        .interface_id = interface_id,
        .object_id = object_id,
    };
    int64_t result = (int64_t)sys_rpc(
        port, SERVICE_PORT_RPC_MINT_REMOTE_V2,
        (uint64_t)(uintptr_t)&mint, sizeof(mint));
    return result > 0 && result <= UINT32_MAX ? (uint32_t)result
                                              : NEVA_INVALID_HANDLE;
}

static InitStatus prepare_control(InitCapabilityBackend* context) {
    uint64_t interface_id = INITD_CONTROL_INTERFACE;
    context->control_port = create_port(
        context->factory, interface_id, 0, 8, 8);
    context->control_remote = mint_remote(
        context->control_port, interface_id,
        (1U << (INITD_CONTROL_READY - 1U))
            | (1U << (INITD_CONTROL_WATCHDOG - 1U)), 0);
    if (!context->control_port || !context->control_remote) {
        return INIT_STATUS_BACKEND;
    }

    NevaServicePortBindV1 bind = {
        .magic = NEVA_SERVICE_BIND_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(bind),
        .expected_generation = 1,
        .domain_handle = context->init_domain,
    };
    int64_t binding = (int64_t)sys_rpc(
        context->control_port, SERVICE_PORT_RPC_BIND,
        (uint64_t)(uintptr_t)&bind, sizeof(bind));
    if (binding <= 0 || binding > UINT32_MAX) return INIT_STATUS_BACKEND;
    context->control_binding = (uint32_t)binding;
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
    context->credential = startup_handle("credential", 0);
    context->devices = startup_handle(
        "devices", NEVA_OBJECT_TYPE_DEVICE_CATALOG);
    context->init_domain = startup_handle(
        "domain", NEVA_OBJECT_TYPE_SERVICE_DOMAIN);
    if (!context->factory || !context->bundle || !context->console
        || !context->system || !context->credential
        || !context->devices || !context->init_domain) {
        return INIT_STATUS_BACKEND;
    }
    int64_t ready = sys_event_create(0, 1);
    if (ready <= 0 || ready > UINT32_MAX) return INIT_STATUS_BACKEND;
    context->boot_ready = (uint32_t)ready;
    int credential_required = 0;
    for (uint16_t index = 0; index < manifest->capability_count; index++) {
        if (init_manifest_string_equals(
                manifest, manifest->capabilities[index].provider,
                "bootstrap.credential")) {
            credential_required = 1;
            break;
        }
    }
    if (!credential_required) {
        (void)sys_handle_close(context->credential);
        context->credential = 0;
    }
    context->virtual_cookie = 0x80000000U;
    for (uint32_t view = 0; view < 3; view++) {
        uint64_t interface_id = NEVA_NAMED_INTERFACE_ID + view + 1U;
        context->catalog_port[view] = create_port(
            context->factory, interface_id,
            NEVA_SERVICE_PORT_FLAG_ACTIVATABLE, 8, 8);
        uint32_t methods = neva_named_method_mask(NAMED_RPC_LOOKUP);
        if (view == NEVA_NAMED_VIEW_ADMIN - 1U) {
            methods |= neva_named_method_mask(NAMED_RPC_COUNT);
        }
        context->catalog_remote[view] = mint_remote(
            context->catalog_port[view], interface_id, methods, 0);
        if (!context->catalog_port[view] || !context->catalog_remote[view]) {
            return INIT_STATUS_BACKEND;
        }
    }
    if (sys_ns_register("named",
                        context->catalog_remote[NEVA_NAMED_VIEW_PUBLIC - 1U],
                        HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC) < 0) {
        return INIT_STATUS_BACKEND;
    }
    uint32_t bootstrap_catalog = sys_ns_lookup("named");
    int64_t path_spawn = (int64_t)sys_spawn("rescue");
    int64_t console_spawn = (int64_t)sys_spawn_with_console(
        "rescue", context->console, NULL, 0);
    if (!bootstrap_catalog || sys_ns_lookup("vfs") != NEVA_INVALID_HANDLE
        || sys_ns_lookup("console") != NEVA_INVALID_HANDLE
        || path_spawn != NEVA_STATUS_NOT_SUPPORTED
        || console_spawn != NEVA_STATUS_NOT_SUPPORTED) {
        if (bootstrap_catalog) (void)sys_handle_close(bootstrap_catalog);
        return INIT_STATUS_BACKEND;
    }
    (void)sys_handle_close(bootstrap_catalog);
    neva_println("B9_COMPATIBILITY_REMOVAL: fixed catalog/no path spawn PASS");
    (void)sys_handle_close(
        context->catalog_remote[NEVA_NAMED_VIEW_PUBLIC - 1U]);
    context->catalog_remote[NEVA_NAMED_VIEW_PUBLIC - 1U] = 0;
    for (uint16_t unit = 0; unit < manifest->unit_count; unit++) {
        if (unit_executable_is(manifest, unit, "authd")
            || unit_executable_is(manifest, unit, "compositord")
            || unit_executable_is(manifest, unit, "tcpipd")
            || unit_executable_is(manifest, unit, "netd")
            || unit_executable_is(manifest, unit, "blockd")
            || unit_executable_is(manifest, unit, "fsd")
            || unit_executable_is(manifest, unit, "vfsd")
            || unit_executable_is(manifest, unit, "ttyd")) {
            int is_blockd = unit_executable_is(manifest, unit, "blockd");
            int is_fsd = unit_executable_is(manifest, unit, "fsd");
            int is_vfsd = unit_executable_is(manifest, unit, "vfsd");
            int is_netd = unit_executable_is(manifest, unit, "netd");
            int is_authd = unit_executable_is(manifest, unit, "authd");
            int is_ttyd = unit_executable_is(manifest, unit, "ttyd");
            uint64_t interface_id = is_blockd ? NEVA_BLOCK_VOLUME_INTERFACE_ID
                : is_fsd ? NEVA_MOUNT_PROVIDER_INTERFACE_ID
                : is_vfsd ? NEVA_NAMESPACE_INTERFACE_ID
                : is_netd ? NEVA_NET_DRIVER_INTERFACE_ID
                : is_authd ? NEVA_AUTH_INTERFACE_ID
                : is_ttyd ? NEVA_TTY_CONTROLLER_INTERFACE_ID
                : NEVA_ACTIVATION_INTERFACE_BASE + unit + 1U;
            context->activation_port[unit] = create_port(
                context->factory, interface_id,
                NEVA_SERVICE_PORT_FLAG_ACTIVATABLE, 8, 8);
            context->activation_remote[unit] =
                (is_blockd || is_fsd || is_vfsd || is_netd || is_ttyd)
                ? mint_remote_v2(
                      context->activation_port[unit],
                      is_ttyd ? NEVA_OBJECT_TYPE_TTY_CONTROLLER
                      : is_fsd ? NEVA_OBJECT_TYPE_MOUNT_PROVIDER
                             : is_vfsd ? NEVA_OBJECT_TYPE_NAMESPACE_VIEW
                                       : NEVA_OBJECT_TYPE_REMOTE_OBJECT,
                      interface_id, 1,
                      is_ttyd
                          ? neva_tty_method_mask(TTY_CONTROLLER_RPC_QUERY)
                                | neva_tty_method_mask(
                                      TTY_CONTROLLER_RPC_OPEN_UART)
                                | neva_tty_method_mask(
                                      TTY_CONTROLLER_RPC_CREATE_PTY)
                                | neva_tty_method_mask(TTY_CONTROLLER_RPC_DUP_CLIENT)
                      : is_netd
                          ? (1U << (NET_DRIVER_RPC_QUERY - 1U))
                                | (1U << (NET_DRIVER_RPC_OPEN_RING - 1U))
                                | (1U << (NET_DRIVER_RPC_KICK - 1U))
                                | (1U << (NET_DRIVER_RPC_CLOSE - 1U))
                          : is_blockd
                          ? (1U << (BLOCK_VOLUME_RPC_QUERY - 1U))
                                | (1U << (BLOCK_VOLUME_RPC_OPEN_QUEUE - 1U))
                                | (1U << (BLOCK_VOLUME_RPC_FLUSH - 1U))
                                | (1U << (BLOCK_VOLUME_RPC_DISCARD - 1U))
                                | (1U << (BLOCK_VOLUME_RPC_QUEUE_STATS - 1U))
                          : is_fsd
                          ? (1U << (MOUNT_PROVIDER_RPC_QUERY - 1U))
                                | (1U << (MOUNT_PROVIDER_RPC_OPEN_ROOT - 1U))
                                | (1U << (MOUNT_PROVIDER_RPC_HEALTH - 1U))
                                | (1U << (MOUNT_PROVIDER_RPC_FLUSH - 1U))
                                | (1U << (MOUNT_PROVIDER_RPC_PREPARE_UNMOUNT
                                          - 1U))
                          : (1U << (NAMESPACE_RPC_QUERY - 1U))
                                | (1U << (NAMESPACE_RPC_RESOLVE - 1U)),
                      NEVA_REMOTE_FLAG_ALLOW_ASYNC)
                : mint_remote(
                      context->activation_port[unit], interface_id,
                      neva_named_method_mask(SERVICE_ACTIVATION_RPC_RESOLVE)
                          | (is_authd ? neva_named_method_mask(2U) : 0),
                      NEVA_REMOTE_FLAG_ALLOW_ASYNC);
            if (!context->activation_port[unit]
                || !context->activation_remote[unit]) {
                return INIT_STATUS_BACKEND;
            }
            if (is_blockd) {
                context->block_volume[0] = context->activation_remote[unit];
                for (uint32_t volume = 1; volume < 4; volume++) {
                    context->block_volume[volume] = mint_remote_v2(
                        context->activation_port[unit],
                        NEVA_OBJECT_TYPE_REMOTE_OBJECT, interface_id,
                        volume + 1U,
                        (1U << (BLOCK_VOLUME_RPC_QUERY - 1U))
                            | (1U << (BLOCK_VOLUME_RPC_OPEN_QUEUE - 1U))
                            | (1U << (BLOCK_VOLUME_RPC_FLUSH - 1U))
                            | (1U << (BLOCK_VOLUME_RPC_DISCARD - 1U))
                            | (1U << (BLOCK_VOLUME_RPC_QUEUE_STATS - 1U)),
                        NEVA_REMOTE_FLAG_ALLOW_ASYNC);
                    if (!context->block_volume[volume]) {
                        return INIT_STATUS_BACKEND;
                    }
                }
            }
        }
    }
    uint32_t namespace_port = NEVA_INVALID_HANDLE;
    for (uint16_t unit = 0; unit < manifest->unit_count; unit++) {
        if (unit_name_is(manifest, unit, "vfsd.service")) {
            namespace_port = context->activation_port[unit];
            break;
        }
    }
    if (!namespace_port && !NEVA_USB_SERVICE) return INIT_STATUS_BACKEND;
    for (uint16_t unit = 0; unit < manifest->unit_count; unit++) {
        const InitUnit* definition = &manifest->units[unit];
        if (definition->kind != INIT_UNIT_SERVICE) {
            continue;
        }
        if (NEVA_USB_SERVICE) {
            // The RAM-only qualification profile deliberately launches no VFS.
            // Absence of authority implements its empty roots; reject policy
            // that would silently lose requested filesystem access.
            if (definition->root_mode != INIT_ROOT_EMPTY || definition->private_tmp
                || manifest->fs_rule_count) return INIT_STATUS_BACKEND;
            continue;
        }
        if (unit_executable_is(manifest, unit, "netd")
            || unit_executable_is(manifest, unit, "ttyd")) {
            // Root=empty with no filesystem rules is represented by absence of
            // a namespace capability. This also avoids retaining a useless
            // initd handle across driver restarts.
            continue;
        }
        context->unit_namespace[unit] = mint_remote_v2(
            namespace_port, NEVA_OBJECT_TYPE_NAMESPACE_VIEW,
            NEVA_NAMESPACE_INTERFACE_ID,
            NEVA_NAMESPACE_UNIT_VIEW_BASE + unit + 1U,
            (1U << (NAMESPACE_RPC_QUERY - 1U))
                | (1U << (NAMESPACE_RPC_RESOLVE - 1U)),
            NEVA_REMOTE_FLAG_ALLOW_ASYNC);
        if (!context->unit_namespace[unit]) return INIT_STATUS_BACKEND;
    }
    // The administrator catalog view is a port-side policy surface; no normal
    // unit receives its client remote. Drop that unused client capability while
    // retaining the stable port delegated to named.
    (void)sys_handle_close(
        context->catalog_remote[NEVA_NAMED_VIEW_ADMIN - 1U]);
    context->catalog_remote[NEVA_NAMED_VIEW_ADMIN - 1U] = 0;
    InitStatus status = prepare_control(context);
    if (status == INIT_STATUS_OK) {
        (void)sys_handle_close(context->control_port);
        context->control_port = 0;
        // The control binding retains the init domain reference. Keeping the
        // bootstrap handle as well consumes a scarce per-process slot without
        // contributing authority needed after initialization.
        (void)sys_handle_close(context->init_domain);
        context->init_domain = 0;
    }
    return status;
}

static int provider_handle(InitCapabilityBackend* context,
                           const InitManifest* manifest,
                           const InitCapability* capability,
                           uint32_t* handle) {
    const char* provider = init_manifest_string(manifest, capability->provider);
    if (!provider || !handle) return -1;
    if (init_manifest_string_equals(
            manifest, capability->provider, "bootstrap.console")) {
        *handle = context->console;
    } else if (init_manifest_string_equals(
                   manifest, capability->provider, "bootstrap.bundle")) {
        *handle = context->bundle;
    } else if (init_manifest_string_equals(
                   manifest, capability->provider, "bootstrap.credential")) {
        *handle = context->credential;
    } else if (init_manifest_string_equals(
                   manifest, capability->provider, "bootstrap.system")) {
        *handle = context->system;
    } else if (init_manifest_string_equals(
                   manifest, capability->provider, "bootstrap.devices")) {
        *handle = context->devices;
    } else if (init_manifest_string_equals(
                   manifest, capability->provider, "session.factory")) {
        if (!context->user_factory[capability->unit]) {
            context->user_factory[capability->unit] = create_user_factory(
                context->factory);
        }
        *handle = context->user_factory[capability->unit];
    } else if (init_manifest_string_equals(
                   manifest, capability->provider, "session.autologin")) {
        if (!context->session_autologin) {
            for (uint16_t unit = 0; unit < manifest->unit_count; unit++) {
                if (!unit_executable_is(manifest, unit, "authd")) continue;
                context->session_autologin = mint_remote_v2(
                    context->activation_port[unit],
                    NEVA_OBJECT_TYPE_REMOTE_OBJECT, NEVA_AUTH_INTERFACE_ID,
                    NEVA_SESSION_AUTOLOGIN_OBJECT_ID, 1U, 0);
                break;
            }
        }
        *handle = context->session_autologin;
    } else if (init_manifest_string_equals(
                   manifest, capability->provider, "auth.service")) {
        *handle = NEVA_INVALID_HANDLE;
        for (uint16_t unit = 0; unit < manifest->unit_count; unit++) {
            if (unit_executable_is(manifest, unit, "authd")) {
                *handle = context->activation_remote[unit];
                break;
            }
        }
    } else if (init_manifest_string_equals(
                   manifest, capability->provider, "tty.service")) {
        *handle = NEVA_INVALID_HANDLE;
        for (uint16_t unit = 0; unit < manifest->unit_count; unit++) {
            if (unit_executable_is(manifest, unit, "ttyd")) {
                *handle = context->activation_remote[unit];
                break;
            }
        }
    } else if (init_manifest_string_equals(
                   manifest, capability->provider, "compositor.service")) {
        *handle = NEVA_INVALID_HANDLE;
        for (uint16_t unit = 0; unit < manifest->unit_count; unit++) {
            if (unit_executable_is(manifest, unit, "compositord")) {
                *handle = context->activation_remote[unit];
                break;
            }
        }
    } else if (init_manifest_string_equals(
                   manifest, capability->provider, "tcpip.service")) {
        *handle = NEVA_INVALID_HANDLE;
        for (uint16_t unit = 0; unit < manifest->unit_count; unit++) {
            if (unit_executable_is(manifest, unit, "tcpipd")) {
                *handle = context->activation_remote[unit];
                break;
            }
        }
    } else if (init_manifest_string_equals(
                   manifest, capability->provider, "blockd.volume")) {
        *handle = NEVA_INVALID_HANDLE;
        for (uint16_t unit = 0; unit < manifest->unit_count; unit++) {
            if (unit_executable_is(manifest, unit, "blockd")) {
                *handle = context->activation_remote[unit];
                break;
            }
        }
    } else if (init_manifest_string_equals(
                   manifest, capability->provider, "blockd.fat32")) {
        *handle = context->block_volume[1];
    } else if (init_manifest_string_equals(
                   manifest, capability->provider, "blockd.ext4")) {
        *handle = context->block_volume[2];
    } else if (init_manifest_string_equals(
                   manifest, capability->provider, "blockd.nevfs")) {
        *handle = context->block_volume[3];
    } else if (init_manifest_string_equals(
                   manifest, capability->provider, "fsd.fat32")) {
        *handle = NEVA_INVALID_HANDLE;
        for (uint16_t unit = 0; unit < manifest->unit_count; unit++) {
            if (unit_name_is(manifest, unit, "fat32fs.service")) {
                *handle = context->activation_remote[unit];
            }
        }
    } else if (init_manifest_string_equals(
                   manifest, capability->provider, "fsd.ext4")) {
        *handle = NEVA_INVALID_HANDLE;
        for (uint16_t unit = 0; unit < manifest->unit_count; unit++) {
            if (unit_name_is(manifest, unit, "ext4fs.service")) {
                *handle = context->activation_remote[unit];
            }
        }
    } else if (init_manifest_string_equals(
                   manifest, capability->provider, "fsd.nevfs")) {
        *handle = NEVA_INVALID_HANDLE;
        for (uint16_t unit = 0; unit < manifest->unit_count; unit++) {
            if (unit_name_is(manifest, unit, "nevfsfs.service")) {
                *handle = context->activation_remote[unit];
            }
        }
    } else if (init_manifest_string_equals(
                   manifest, capability->provider, "vfsd.namespace")) {
        *handle = NEVA_INVALID_HANDLE;
        for (uint16_t unit = 0; unit < manifest->unit_count; unit++) {
            if (unit_name_is(manifest, unit, "vfsd.service")) {
                *handle = context->activation_remote[unit];
            }
        }
    } else if (init_manifest_string_equals(
                   manifest, capability->provider, "netd.driver")) {
        *handle = NEVA_INVALID_HANDLE;
        for (uint16_t unit = 0; unit < manifest->unit_count; unit++) {
            if (unit_name_is(manifest, unit, "netd.service")) {
                if (!context->activation_remote[unit]) {
                    context->activation_remote[unit] = mint_remote_v2(
                        context->activation_port[unit],
                        NEVA_OBJECT_TYPE_REMOTE_OBJECT,
                        NEVA_NET_DRIVER_INTERFACE_ID, 1,
                        (1U << (NET_DRIVER_RPC_QUERY - 1U))
                            | (1U << (NET_DRIVER_RPC_OPEN_RING - 1U))
                            | (1U << (NET_DRIVER_RPC_KICK - 1U))
                            | (1U << (NET_DRIVER_RPC_CLOSE - 1U)),
                        NEVA_REMOTE_FLAG_ALLOW_ASYNC);
                }
                *handle = context->activation_remote[unit];
            }
        }
    } else {
        return -1;
    }
    return *handle == NEVA_INVALID_HANDLE ? -1 : 0;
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

    int is_named = unit_executable_is(manifest, unit, "named");
    int is_sessiond = unit_executable_is(manifest, unit, "sessiond");
    uint32_t session_executable = 0;

    const char* executable_name = init_manifest_string(
        manifest, definition->executable);
    if (!executable_name) return INIT_STATUS_CORRUPT;
    int64_t executable = (int64_t)sys_rpc(
        context->bundle, BOOT_BUNDLE_RPC_OPEN_EXECUTABLE,
        (uint64_t)(uintptr_t)executable_name, definition->executable.length);
    if (executable <= 0 || executable > UINT32_MAX) {
        neva_print("initd: executable open failed unit=");
        neva_println(executable_name);
        return INIT_STATUS_BACKEND;
    }

    uint32_t flags = (definition->flags & INITD_UNIT_FLAG_CRITICAL)
        ? NEVA_DOMAIN_FLAG_CRITICAL : 0;
    int vm_failure = unit_name_is(manifest, unit, "vm-failure.service");
    uint32_t max_processes = vm_failure ? 3U
        : (unit_name_is(manifest, unit, "vfs-client.service")
           || (NEVA_USB_SERVICE && unit_name_is(manifest, unit, "usbcheck.service"))) ? 2U : 1U;
    uint32_t domain = create_domain(
        context->factory, flags, max_processes);
    if (!domain) {
        neva_print("initd: domain create failed unit=");
        neva_println(executable_name);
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
    if (context->activation_port[unit] != NEVA_INVALID_HANDLE
        && append_binding(blob, &binding_count, &name_cursor,
                          context->activation_port[unit],
                          HANDLE_RIGHT_RPC | HANDLE_RIGHT_ADMIN
                              | HANDLE_RIGHT_INSPECT,
                          NEVA_SPAWN_TRANSFER_COPY, "activation", 10)
               != INIT_STATUS_OK) {
        goto fail;
    }
    if (is_named) {
        static const char* port_names[] = {
            "public.port", "system.port", "admin.port",
        };
        static const size_t port_name_lengths[] = { 11, 11, 10 };
        for (uint32_t view = 0; view < 3; view++) {
            if (append_binding(blob, &binding_count, &name_cursor,
                               context->catalog_port[view],
                               HANDLE_RIGHT_RPC | HANDLE_RIGHT_ADMIN
                                   | HANDLE_RIGHT_INSPECT,
                               NEVA_SPAWN_TRANSFER_COPY, port_names[view],
                               port_name_lengths[view]) != INIT_STATUS_OK) {
                goto fail;
            }
        }
        static const char* service_names[] = { "auth", "compositor", "tcpip" };
        static const char* executable_names[] = {
            "authd", "compositord", "tcpipd",
        };
        static const size_t service_name_lengths[] = { 4, 10, 5 };
        for (uint32_t service = 0; service < 3; service++) {
            int service_unit = -1;
            for (uint16_t candidate = 0;
                 candidate < manifest->unit_count; candidate++) {
                if (unit_executable_is(
                        manifest, candidate, executable_names[service])) {
                    service_unit = candidate;
                    break;
                }
            }
            if (service_unit < 0 && NEVA_SILT_MINIMAL) continue;
            if (service_unit < 0
                || context->activation_remote[service_unit]
                       == NEVA_INVALID_HANDLE
                || append_binding(
                       blob, &binding_count, &name_cursor,
                       context->activation_remote[service_unit],
                       HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC
                           | HANDLE_RIGHT_TRANSFER,
                       NEVA_SPAWN_TRANSFER_COPY, service_names[service],
                       service_name_lengths[service]) != INIT_STATUS_OK) {
                goto fail;
            }
        }
    }
    if (definition->service_type == INIT_SERVICE_NOTIFY
        && append_binding(blob, &binding_count, &name_cursor,
                          context->control_remote,
                          HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC,
                          NEVA_SPAWN_TRANSFER_COPY, "control", 7)
               != INIT_STATUS_OK) {
        goto fail;
    }
    uint32_t filesystem_root = context->unit_namespace[unit];
    if (filesystem_root
        && append_binding(
               blob, &binding_count, &name_cursor,
               filesystem_root,
               HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT
                   | (is_sessiond ? HANDLE_RIGHT_TRANSFER : 0),
               NEVA_SPAWN_TRANSFER_COPY, "fs.root", 7) != INIT_STATUS_OK) {
        goto fail;
    }
    if (is_sessiond) {
        if (!context->job_control[unit]) {
            NevaJobControlCreateV1 job_create = {
                .magic = NEVA_JOB_CONTROL_CREATE_MAGIC,
                .version = NEVA_JOB_CONTROL_ABI_VERSION,
                .size = sizeof(job_create),
                .max_groups = NEVA_JOB_CONTROL_MAX_GROUPS,
                .max_members = NEVA_PROCESS_GROUP_MAX_MEMBERS,
            };
            int64_t job_control = (int64_t)sys_rpc(
                context->factory, PROCESS_FACTORY_RPC_CREATE_JOB_CONTROL,
                (uint64_t)(uintptr_t)&job_create, sizeof(job_create));
            if (job_control <= 0 || job_control > UINT32_MAX) goto fail;
            context->job_control[unit] = (uint32_t)job_control;
        }
        if (unit_name_is(manifest, unit, "shell.service")
            && append_binding(blob, &binding_count, &name_cursor, context->boot_ready,
                HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC | HANDLE_RIGHT_TRANSFER,
                NEVA_SPAWN_TRANSFER_COPY, "boot.ready", 10) != INIT_STATUS_OK) goto fail;
        static const char shell_name[] = "shell";
        int64_t opened = (int64_t)sys_rpc(
            context->bundle, BOOT_BUNDLE_RPC_OPEN_EXECUTABLE,
            (uint64_t)(uintptr_t)shell_name, sizeof(shell_name) - 1U);
        if (opened <= 0 || opened > UINT32_MAX) goto fail;
        session_executable = (uint32_t)opened;
        if (append_binding(
                blob, &binding_count, &name_cursor, session_executable,
                HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC | HANDLE_RIGHT_EXECUTE
                    | HANDLE_RIGHT_EXECUTE_MAP | HANDLE_RIGHT_TRANSFER,
                NEVA_SPAWN_TRANSFER_COPY, "session.exec", 12)
                != INIT_STATUS_OK) {
            goto fail;
        }
        if (append_binding(
                blob, &binding_count, &name_cursor, context->job_control[unit],
                HANDLE_RIGHT_RPC | HANDLE_RIGHT_ADMIN | HANDLE_RIGHT_INSPECT
                    | HANDLE_RIGHT_TRANSFER,
                NEVA_SPAWN_TRANSFER_COPY, "job.control", 11)
                != INIT_STATUS_OK) {
            goto fail;
        }
    }
    if (unit_name_is(manifest, unit, "vm-failure.service")
        && append_binding(
               blob, &binding_count, &name_cursor, (uint32_t)executable,
               HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC | HANDLE_RIGHT_EXECUTE
                   | HANDLE_RIGHT_EXECUTE_MAP,
               NEVA_SPAWN_TRANSFER_COPY, "exec", 4) != INIT_STATUS_OK) {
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
    if (session_executable) (void)sys_handle_close(session_executable);
    (void)sys_handle_close((uint32_t)executable);
    if (process <= 0 || process > UINT32_MAX) {
        neva_print("initd: spawn failed unit=");
        neva_print(executable_name);
        neva_print(" status=");
        neva_print_int((uint64_t)process);
        neva_putc('\n');
        (void)sys_handle_close(domain);
        return INIT_STATUS_BACKEND;
    }
    if (is_sessiond) {
        context->user_factory[unit] = 0;
        context->session_autologin = 0;
    }
    context->domain[unit] = domain;
    context->process[unit] = (uint32_t)process;
    NevaProcessInfoV1 process_info;
    if ((NevaStatus)(int64_t)sys_rpc(
            context->process[unit], PROCESS_RPC_QUERY,
            (uint64_t)(uintptr_t)&process_info, sizeof(process_info))
            != NEVA_STATUS_OK
        || process_info.process_id == 0) {
        goto spawned_fail;
    }
    context->process_pid[unit] = process_info.process_id;
    if (unit_name_is(manifest, unit, "tcpip.service")) {
        for (uint16_t candidate = 0; candidate < manifest->unit_count;
             candidate++) {
            if (!unit_name_is(manifest, candidate, "netd.service")) continue;
            (void)sys_handle_close(context->activation_remote[candidate]);
            context->activation_remote[candidate] = 0;
            break;
        }
    }
    (void)sys_handle_close(domain);
    context->domain[unit] = 0;
    *process_cookie = (uint32_t)process;
    neva_print("initd: start unit=");
    neva_println(init_manifest_string(manifest, definition->name));
    return INIT_STATUS_OK;

spawned_fail:
    (void)sys_rpc(context->process[unit], PROCESS_RPC_TERMINATE,
                  INIT_RESULT_SIGNAL, 0);
    (void)sys_handle_close(context->process[unit]);
    (void)sys_handle_close(domain);
    context->process[unit] = 0;
    return INIT_STATUS_BACKEND;

fail:
    neva_print("initd: binding failed unit=");
    neva_println(executable_name);
    (void)sys_handle_close((uint32_t)executable);
    if (session_executable) (void)sys_handle_close(session_executable);
    if (is_sessiond && context->user_factory[unit]) {
        (void)sys_handle_close(context->user_factory[unit]);
        context->user_factory[unit] = 0;
    }
    if (is_sessiond && context->session_autologin) {
        (void)sys_handle_close(context->session_autologin);
        context->session_autologin = 0;
    }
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

    uint32_t domain = create_domain(
        context->factory, NEVA_DOMAIN_FLAG_CRITICAL, 1);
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
    uint32_t binding = context->control_binding;
    if (!binding) return;
    uint64_t receive_now = sys_rpc(
        context->system, SYSTEM_RPC_UPTIME, 0, 0);
    NevaServiceInvocation invocation = sys_service_recv(
        binding, (receive_now + 1U) * 1000000ULL);
    if (invocation.status != NEVA_STATUS_OK) return;
    InitStatus status = INIT_STATUS_STALE;
    if (invocation.arg0 > 0
        && invocation.arg0 <= supervisor->manifest->unit_count) {
        uint16_t unit = (uint16_t)invocation.arg0 - 1U;
        if (context->process_pid[unit] == invocation.caller_pid) {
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
        if (status == INIT_STATUS_OK && invocation.method == INITD_CONTROL_READY) {
            neva_print("initd: ready unit=");
            neva_println(init_manifest_string(
                supervisor->manifest, supervisor->manifest->units[unit].name));
        }
    }
    (void)sys_service_reply(binding, invocation.invocation,
                            (uint64_t)(int64_t)status, 0);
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
        NevaWaitResult waited = sys_wait_capability(
            process, WAIT_REPORT_EXITED | WAIT_NOHANG,
            NEVA_DEADLINE_INFINITE);
        if (waited.status == NEVA_STATUS_WOULD_BLOCK) continue;
        if (waited.status != NEVA_STATUS_OK
            || waited.kind != WAIT_KIND_EXITED
            || waited.child_pid != info.process_id) {
            continue;
        }
        InitUnitResult result = info.exit_status == 0
            ? INIT_RESULT_SUCCESS : INIT_RESULT_EXIT_CODE;
        uint32_t generation = supervisor->units[unit].generation;
        (void)sys_handle_close(process);
        if (context->domain[unit]) {
            (void)sys_handle_close(context->domain[unit]);
        }
        context->process[unit] = 0;
        context->process_pid[unit] = 0;
        context->domain[unit] = 0;
        (void)init_supervisor_notify_exit(
            supervisor, unit, generation, result, now_ms);
        neva_print("initd: exit unit=");
        neva_println(init_manifest_string(
            supervisor->manifest, supervisor->manifest->units[unit].name));
    }
}
