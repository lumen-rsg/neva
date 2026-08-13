//
// init — The Neva OS service manager (PID 11)
//
// Reads init.cfg from ramfs and launches services in declaration order.
// Services are spawned sequentially with a yield between each to allow
// the previous service to initialize before the next starts.
//
// Config format (one service per line):
//   service <name>
//   service <name> after=<dep1>,<dep2>
//
// The "after=" clause is currently informational — services are always
// launched in the order they appear in init.cfg.
//

#include "libneva.h"

#define MAX_SERVICES 16
#define MAX_NAME     32

typedef struct {
    char name[MAX_NAME];
    int  launched;
    uint32_t process;
} ServiceDecl;

// Parse init.cfg into service declarations.
// Returns the number of services parsed.
static int parse_config(const char* cfg, int cfg_len, ServiceDecl* services) {
    int count = 0;
    int pos = 0;

    while (pos < cfg_len && count < MAX_SERVICES) {
        // Skip whitespace
        while (pos < cfg_len && (cfg[pos] == ' ' || cfg[pos] == '\t' || cfg[pos] == '\n'))
            pos++;
        if (pos >= cfg_len) break;

        // Expect "service " prefix (8 chars including the space)
        const char* prefix = "service ";
        int prefix_len = 8;
        int match = 1;
        for (int i = 0; i < prefix_len; i++) {
            if (pos + i >= cfg_len || cfg[pos + i] != prefix[i]) {
                match = 0;
                break;
            }
        }

        if (!match) {
            // Skip to next line
            while (pos < cfg_len && cfg[pos] != '\n') pos++;
            continue;
        }

        pos += prefix_len;

        // Read service name (up to next space, tab, newline, or end)
        ServiceDecl* sd = &services[count];
        int npos = 0;
        while (pos < cfg_len && cfg[pos] != ' ' && cfg[pos] != '\t'
               && cfg[pos] != '\n' && cfg[pos] != '\0' && npos < MAX_NAME - 1) {
            sd->name[npos++] = cfg[pos++];
        }
        sd->name[npos] = '\0';
        sd->launched = 0;
        sd->process = 0;

        // Skip rest of line (including any after= clause)
        while (pos < cfg_len && cfg[pos] != '\n') pos++;

        if (sd->name[0] != '\0') count++;
    }

    return count;
}

static uint32_t startup_handle(const char* name, uint32_t type) {
    NevaStartupHandleV1 record;
    if (neva_startup_find(name, &record) != NEVA_STATUS_OK
        || (type != 0 && record.object_type != type)) {
        return NEVA_INVALID_HANDLE;
    }
    return record.handle;
}

static uint32_t capability_spawn(uint32_t factory, uint32_t domain,
                                 uint32_t bootstrap_vfs,
                                 uint32_t console, uint32_t system,
                                 const char* name, uint32_t unit_id,
                                 uint32_t extra_handle,
                                 const char* extra_name,
                                 uint32_t extra_rights) {
    char path[40] = "/bin/";
    size_t length = strlen(name);
    if (length == 0 || length > sizeof(path) - 6U) return NEVA_INVALID_HANDLE;
    for (size_t i = 0; i < length; i++) path[i + 5U] = name[i];
    path[length + 5U] = '\0';
    uint32_t executable = (uint32_t)sys_rpc(
        bootstrap_vfs, VFS_RPC_OPEN_EXEC, (uint64_t)(uintptr_t)path, 0);
    if (executable == NEVA_INVALID_HANDLE || executable == UINT32_MAX) {
        return NEVA_INVALID_HANDLE;
    }

    uint8_t blob[256];
    memset(blob, 0, sizeof(blob));
    NevaSpawnSpecV1* spec = (NevaSpawnSpecV1*)blob;
    NevaSpawnHandleV1* bindings = (NevaSpawnHandleV1*)(blob + sizeof(*spec));
    const char names[] = "consolevfssystem";
    uint16_t binding_count = extra_handle ? 4 : 3;
    uint32_t names_offset = sizeof(*spec) + binding_count * sizeof(*bindings);
    uint32_t names_length = sizeof(names) - 1U;
    memcpy(blob + names_offset, names, names_length);
    size_t extra_name_length = 0;
    if (extra_handle) {
        extra_name_length = strlen(extra_name);
        if (extra_name_length == 0
            || extra_name_length > NEVA_BOOTSTRAP_NAME_MAX) {
            (void)sys_handle_close(executable);
            return NEVA_INVALID_HANDLE;
        }
        memcpy(blob + names_offset + names_length, extra_name,
               extra_name_length);
        names_length += (uint32_t)extra_name_length;
    }
    *spec = (NevaSpawnSpecV1){
        .magic = NEVA_SPAWN_SPEC_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .header_size = sizeof(*spec),
        .total_size = names_offset + names_length,
        .executable_handle = executable,
        .domain_handle = domain,
        .arguments_offset = sizeof(*spec),
        .bindings_offset = sizeof(*spec),
        .names_offset = names_offset,
        .names_length = names_length,
        .binding_count = binding_count,
        .unit_id = unit_id,
        .instance_generation = 1,
    };
    bindings[0] = (NevaSpawnHandleV1){
        .source_handle = console,
        .requested_rights = HANDLE_RIGHT_ALL,
        .transfer = NEVA_SPAWN_TRANSFER_COPY,
        .name_length = 7,
        .name_offset = names_offset,
    };
    bindings[1] = (NevaSpawnHandleV1){
        .source_handle = bootstrap_vfs,
        .requested_rights = HANDLE_RIGHT_ALL,
        .transfer = NEVA_SPAWN_TRANSFER_COPY,
        .name_length = 3,
        .name_offset = names_offset + 7U,
    };
    bindings[2] = (NevaSpawnHandleV1){
        .source_handle = system,
        .requested_rights = HANDLE_RIGHT_ALL,
        .transfer = NEVA_SPAWN_TRANSFER_COPY,
        .name_length = 6,
        .name_offset = names_offset + 10U,
    };
    if (extra_handle) {
        bindings[3] = (NevaSpawnHandleV1){
            .source_handle = extra_handle,
            .requested_rights = extra_rights,
            .transfer = NEVA_SPAWN_TRANSFER_COPY,
            .name_length = (uint16_t)extra_name_length,
            .name_offset = names_offset + sizeof(names) - 1U,
        };
    }
    int64_t process = sys_factory_spawn(factory, blob, spec->total_size);
    (void)sys_handle_close(executable);
    return process > 0 && process <= UINT32_MAX ? (uint32_t)process
                                                : NEVA_INVALID_HANDLE;
}

static int wait_service_result(uint32_t slot, uint64_t expected,
                               NevaStatus expected_status) {
    for (;;) {
        NevaServiceResult result = sys_service_wait(slot, NEVA_DEADLINE_INFINITE);
        if (result.status == NEVA_STATUS_WOULD_BLOCK) {
            sys_yield();
            continue;
        }
        int ok = expected_status != NEVA_STATUS_OK
            ? (NevaStatus)(int64_t)result.value == expected_status
            : result.status == NEVA_STATUS_OK && result.value == expected;
        if (!ok) {
            neva_print("B1_WAIT: status=");
            neva_print_int((uint64_t)(int64_t)result.status);
            neva_print(" value=");
            neva_print_int(result.value);
            neva_putc('\n');
        }
        return ok;
    }
}

static int wait_process_exit(uint32_t process) {
    int64_t first_event = (int64_t)sys_rpc(
        process, PROCESS_RPC_DUP_EXIT_EVENT, 0, 0);
    int64_t second_event = (int64_t)sys_rpc(
        process, PROCESS_RPC_DUP_EXIT_EVENT, 0, 0);
    if (first_event <= 0 || first_event > UINT32_MAX
        || second_event <= 0 || second_event > UINT32_MAX
        || sys_event_wait((uint32_t)first_event, NEVA_DEADLINE_INFINITE, 0)
               != NEVA_STATUS_OK
        || sys_event_wait((uint32_t)second_event, NEVA_DEADLINE_INFINITE, 0)
               != NEVA_STATUS_OK) {
        return 0;
    }
    NevaProcessInfoV1 info;
    int ok = (NevaStatus)(int64_t)sys_rpc(
                 process, PROCESS_RPC_QUERY, (uint64_t)(uintptr_t)&info,
                 sizeof(info)) == NEVA_STATUS_OK
        && info.state == NEVA_PROCESS_EXITED;
    (void)sys_handle_close((uint32_t)first_event);
    (void)sys_handle_close((uint32_t)second_event);
    (void)sys_handle_close(process);
    return ok;
}

void main(void) {
    neva_println("init: service manager starting");

    uint32_t factory = startup_handle("factory", NEVA_OBJECT_TYPE_PROCESS_FACTORY);
    uint32_t bootstrap_vfs = neva_catalog_lookup("vfs");
    uint32_t console = startup_handle("console", 0);
    uint32_t system = startup_handle("system", 0);
    if (!factory || !bootstrap_vfs || !console || !system) {
        neva_println("init: B1 bootstrap authority missing");
        sys_exit(1);
    }
    NevaDomainLimitsV1 limits = {
        .magic = NEVA_DOMAIN_LIMITS_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(NevaDomainLimitsV1),
        .max_processes = MAX_SERVICES,
        .max_handles = 512,
        .max_reserved_pages = VM_LIMIT_RESERVED_PAGES,
        .max_committed_private_pages = VM_LIMIT_COMMITTED_PRIVATE_PAGES,
        .max_resident_pages = VM_LIMIT_RESIDENT_PAGES,
        .max_shared_mapped_pages = VM_LIMIT_SHARED_MAPPED_PAGES,
        .max_pinned_pages = VM_LIMIT_PINNED_PAGES,
    };
    int64_t domain_result = sys_factory_create_domain(factory, &limits);
    if (domain_result <= 0 || domain_result > UINT32_MAX) {
        neva_println("init: B1 domain creation failed");
        sys_exit(1);
    }
    uint32_t service_domain = (uint32_t)domain_result;

    // The same explicit VFS capability is used for setup and declared child
    // bootstrap; capability-native spawn never reaches for a global fallback.
    uint32_t vfs_h = bootstrap_vfs;

    // --- First-boot setup: ensure /etc config files exist and are populated ---
    {
        // Check if passwd exists and is non-empty
        int need_setup = 1;
        uint32_t check_h = (uint32_t)sys_rpc(vfs_h, VFS_RPC_OPEN, (uint64_t)"/etc/passwd", 0);
        if (check_h) {
            // File exists — check if it has content
            uint64_t sz = sys_rpc(check_h, FILE_RPC_SIZE, 0, 0); // FILE_RPC_SIZE
            sys_rpc(check_h, FILE_RPC_CLOSE, 0, 0); // close
            if (sz > 0) need_setup = 0;
        }

        if (need_setup) {
            neva_println("init: setting up /etc on nevfs");

            // Create directories (may already exist, that's OK)
            sys_rpc(vfs_h, VFS_RPC_MKDIR, (uint64_t)"/etc", 0);
            sys_rpc(vfs_h, VFS_RPC_MKDIR, (uint64_t)"/home", 0);
            sys_rpc(vfs_h, VFS_RPC_MKDIR, (uint64_t)"/root", 0);

            // Write /etc/passwd (CREATE replaces if exists)
            {
                const char* passwd = "root:x:0:0:root:/root:/bin/nsh\n";
                uint32_t ph = (uint32_t)sys_rpc(vfs_h, VFS_RPC_CREATE, (uint64_t)"/etc/passwd", 0);
                if (ph) {
                    int wlen = (int)sys_rpc(ph, FILE_RPC_WRITE, (uint64_t)passwd, (uint64_t)strlen(passwd));
                    sys_rpc(ph, FILE_RPC_CLOSE, 0, 0); // close
                    if (wlen <= 0) neva_println("init: WARNING: passwd write failed");
                } else {
                    neva_println("init: WARNING: passwd create failed");
                }
            }

            // Write /etc/shadow
            {
                const char* shadow = "root:!:0:0:99999:7:::\n";
                uint32_t sh = (uint32_t)sys_rpc(vfs_h, VFS_RPC_CREATE, (uint64_t)"/etc/shadow", 0);
                if (sh) {
                    int wlen = (int)sys_rpc(sh, FILE_RPC_WRITE, (uint64_t)shadow, (uint64_t)strlen(shadow));
                    sys_rpc(sh, FILE_RPC_CHMOD, 0600, 0);
                    sys_rpc(sh, FILE_RPC_CLOSE, 0, 0);
                    if (wlen <= 0) neva_println("init: WARNING: shadow write failed");
                }
            }

            // Write /etc/group
            {
                const char* group = "root:x:0:\n";
                uint32_t gh = (uint32_t)sys_rpc(vfs_h, VFS_RPC_CREATE, (uint64_t)"/etc/group", 0);
                if (gh) {
                    sys_rpc(gh, FILE_RPC_WRITE, (uint64_t)group, (uint64_t)strlen(group));
                    sys_rpc(gh, FILE_RPC_CLOSE, 0, 0);
                }
            }

            neva_println("init: setup complete");
        }
    }

    // Open init.cfg (bare name — searches all mounts, finds in ramfs)
    uint32_t cfg_h = (uint32_t)sys_rpc(vfs_h, VFS_RPC_OPEN, (uint64_t)"/etc/init.cfg", 0);
    if (cfg_h == 0) {
        neva_println("init: no init.cfg found, launching shell");
        sys_spawn("shell");
        while (1) sys_yield();
    }

    // Read config file
    char cfg_buf[512];
    for (int i = 0; i < 511; i++) cfg_buf[i] = 0;
    int cfg_len = (int)sys_rpc(cfg_h, FILE_RPC_READ, (uint64_t)cfg_buf, 511);
    if (cfg_len <= 0) {
        neva_println("init: failed to read init.cfg, launching shell");
        sys_spawn("shell");
        while (1) sys_yield();
    }
    cfg_buf[cfg_len] = '\0';

    // Parse config
    ServiceDecl services[MAX_SERVICES];
    int svc_count = parse_config(cfg_buf, cfg_len, services);

    neva_print("init: ");
    neva_print_int(svc_count);
    neva_println(" services configured");

    // Launch services in order
    for (int i = 0; i < svc_count; i++) {
        neva_print("init: launching ");
        neva_println(services[i].name);
        services[i].process = capability_spawn(
            factory, service_domain, bootstrap_vfs, console, system,
            services[i].name, (uint32_t)i + 1U, 0, NULL, 0);
        if (!services[i].process) {
            neva_println("init: capability-native spawn failed");
            sys_exit(1);
        }
        services[i].launched = 1;

        // Yield to let the service start before launching the next one
        sys_yield();
    }

    neva_println("init: all services launched");
    neva_println("B1_CAPABILITY_INIT: PASS");

    // Exercise the stable port through activation, server crash, and rebind.
    int64_t activation_result = sys_event_create(0, 1);
    if (activation_result <= 0 || activation_result > UINT32_MAX) sys_exit(1);
    NevaServicePortCreateV1 create = {
        .magic = NEVA_SERVICE_PORT_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(create),
        .flags = NEVA_SERVICE_PORT_FLAG_ACTIVATABLE,
        .activation_event_handle = (uint32_t)activation_result,
        .queue_limit = 4,
        .inflight_limit = 8,
        .interface_id = 0x4231000000000001ULL,
    };
    int64_t port_result = (int64_t)sys_rpc(
        factory, PROCESS_FACTORY_RPC_CREATE_SERVICE_PORT,
        (uint64_t)(uintptr_t)&create, sizeof(create));
    if (port_result <= 0 || port_result > UINT32_MAX) sys_exit(1);
    uint32_t port = (uint32_t)port_result;
    NevaRemoteMintV1 mint = {
        .magic = NEVA_REMOTE_MINT_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(mint),
        .rights = 1,
        .flags = NEVA_REMOTE_FLAG_ALLOW_ASYNC,
        .interface_id = create.interface_id,
    };
    int64_t remote_result = (int64_t)sys_rpc(
        port, SERVICE_PORT_RPC_MINT_REMOTE, (uint64_t)(uintptr_t)&mint,
        sizeof(mint));
    if (remote_result <= 0 || remote_result > UINT32_MAX) sys_exit(1);
    uint32_t remote = (uint32_t)remote_result;
    uint32_t port_rights = HANDLE_RIGHT_RPC | HANDLE_RIGHT_ADMIN
        | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_TRANSFER;

    int64_t slot = sys_service_async_call(
        remote, 1, 20, 22, 0, 0, NEVA_DEADLINE_INFINITE);
    uint32_t server = capability_spawn(
        factory, service_domain, bootstrap_vfs, console, system,
        "test_b1_server", 0xB101U, port, "port", port_rights);
    if (slot < 0 || !server
        || !wait_service_result((uint32_t)slot, 42, NEVA_STATUS_OK)
        || !wait_process_exit(server)) {
        neva_println("B1_SERVICE_PORT: FAIL activation");
        sys_exit(1);
    }
    neva_println("B1_SERVICE_PORT: ACTIVATION PASS");

    slot = sys_service_async_call(
        remote, 1, 1, 2, 0, 0, NEVA_DEADLINE_INFINITE);
    server = capability_spawn(
        factory, service_domain, bootstrap_vfs, console, system,
        "test_b1_server", 0xB102U, port, "port", port_rights);
    if (slot < 0 || !server
        || !wait_service_result((uint32_t)slot, 0,
                                NEVA_STATUS_PEER_RESTARTED)
        || !wait_process_exit(server)) {
        neva_println("B1_SERVICE_PORT: FAIL crash");
        sys_exit(1);
    }
    neva_println("B1_SERVICE_PORT: CRASH PASS");

    slot = sys_service_async_call(
        remote, 1, 30, 12, 0, 0, NEVA_DEADLINE_INFINITE);
    server = capability_spawn(
        factory, service_domain, bootstrap_vfs, console, system,
        "test_b1_server", 0xB103U, port, "port", port_rights);
    if (slot < 0 || !server
        || !wait_service_result((uint32_t)slot, 42, NEVA_STATUS_OK)
        || !wait_process_exit(server)) {
        neva_println("B1_SERVICE_PORT: FAIL rebind");
        sys_exit(1);
    }
    neva_println("B1_SERVICE_PORT: REBIND PASS");

    uint64_t deadline = (sys_rpc(system, SYSTEM_RPC_UPTIME, 0, 0) + 25U)
        * 1000000ULL;
    if (sys_service_call(remote, 1, 4, 5, 0, 0, deadline).status
            != NEVA_STATUS_TIMED_OUT) {
        neva_println("B1_SERVICE_PORT: FAIL sync deadline");
        sys_exit(1);
    }
    NevaServicePortInfoV1 port_info;
    if ((NevaStatus)(int64_t)sys_rpc(
            port, SERVICE_PORT_RPC_QUERY, (uint64_t)(uintptr_t)&port_info,
            sizeof(port_info)) != NEVA_STATUS_OK
        || port_info.queued_calls != 0 || port_info.inflight_calls != 0) {
        neva_println("B1_SERVICE_PORT: FAIL deadline cleanup");
        sys_exit(1);
    }
    slot = sys_service_async_call(
        remote, 1, 19, 23, 0, 0, NEVA_DEADLINE_INFINITE);
    deadline = (sys_rpc(system, SYSTEM_RPC_UPTIME, 0, 0) + 25U)
        * 1000000ULL;
    NevaServiceResult timed_wait = sys_service_wait((uint32_t)slot, deadline);
    if (slot < 0 || timed_wait.status != NEVA_STATUS_TIMED_OUT) {
        neva_println("B1_SERVICE_PORT: FAIL wait deadline");
        sys_exit(1);
    }
    server = capability_spawn(
        factory, service_domain, bootstrap_vfs, console, system,
        "test_b1_server", 0xB103U, port, "port", port_rights);
    if (!server || !wait_service_result((uint32_t)slot, 42, NEVA_STATUS_OK)
        || !wait_process_exit(server)) {
        neva_println("B1_SERVICE_PORT: FAIL wait recovery");
        sys_exit(1);
    }
    neva_println("B1_SERVICE_PORT: DEADLINE PASS");

    uint32_t slots[NEVA_SERVICE_CALLS_PER_PROCESS_MAX];
    for (uint32_t i = 0; i < NEVA_SERVICE_CALLS_PER_PROCESS_MAX; i++) {
        int64_t queued = sys_service_async_call(
            remote, 1, i, i + 10U, 0, 0, NEVA_DEADLINE_INFINITE);
        if (queued < 0) sys_exit(1);
        slots[i] = (uint32_t)queued;
    }
    if (sys_service_async_call(remote, 1, 0, 0, 0, 0,
                               NEVA_DEADLINE_INFINITE)
        != NEVA_STATUS_LIMIT_REACHED) {
        neva_println("B1_SERVICE_PORT: FAIL queue bound");
        sys_exit(1);
    }
    server = capability_spawn(
        factory, service_domain, bootstrap_vfs, console, system,
        "test_b1_server", 0xB104U, port, "port", port_rights);
    for (uint32_t i = 0; i < NEVA_SERVICE_CALLS_PER_PROCESS_MAX; i++) {
        if (!server
            || !wait_service_result(slots[i], i + i + 10U,
                                    NEVA_STATUS_OK)) {
            neva_println("B1_SERVICE_PORT: FAIL queue drain");
            sys_exit(1);
        }
    }
    if (!wait_process_exit(server)) sys_exit(1);
    neva_println("B1_SERVICE_PORT: QUEUE PASS");

    int64_t first_event_result = sys_event_create(0, 1);
    int64_t second_event_result = sys_event_create(0, 1);
    if (first_event_result <= 0 || first_event_result > UINT32_MAX
        || second_event_result <= 0 || second_event_result > UINT32_MAX) {
        neva_println("B4_SERVICE_TRANSFER: FAIL event setup");
        sys_exit(1);
    }
    uint32_t first_event = (uint32_t)first_event_result;
    uint32_t second_event = (uint32_t)second_event_result;
    if (sys_service_call_pair(remote, 1, 0, 0, first_event,
                              NEVA_INVALID_HANDLE, 0,
                              NEVA_DEADLINE_INFINITE).status
            != NEVA_STATUS_INVALID_ARGUMENT
        || sys_event_signal(first_event, 1) != NEVA_STATUS_OK) {
        neva_println("B4_SERVICE_TRANSFER: FAIL atomic reject");
        sys_exit(1);
    }
    server = capability_spawn(
        factory, service_domain, bootstrap_vfs, console, system,
        "test_b1_server", 0xB106U, port, "port", port_rights);
    struct {
        uint32_t magic;
        uint16_t version;
        uint16_t size;
        uint32_t first_handle;
        uint32_t second_handle;
    } pair = {
        .magic = 0x3152504EU,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(pair),
        .first_handle = first_event,
        .second_handle = second_event,
    };
    NevaServiceResult pair_result = sys_service_call_pair(
        remote, 1, (uint64_t)(uintptr_t)&pair, 22, first_event, second_event,
        sizeof(pair),
        NEVA_DEADLINE_INFINITE);
    if (!server || pair_result.status != NEVA_STATUS_OK
        || pair_result.value != 42
        || sys_event_signal(first_event, 1) != NEVA_STATUS_BAD_HANDLE
        || sys_event_signal(second_event, 1) != NEVA_STATUS_BAD_HANDLE
        || !wait_process_exit(server)) {
        neva_println("B4_SERVICE_TRANSFER: FAIL move/borrow");
        sys_exit(1);
    }
    neva_println("B4_SERVICE_TRANSFER: PASS");

    NevaDomainLimitsV1 lifecycle_limits = limits;
    lifecycle_limits.max_processes = 1;
    lifecycle_limits.max_handles = 7;
    int64_t lifecycle_domain_result = sys_factory_create_domain(
        factory, &lifecycle_limits);
    if (lifecycle_domain_result <= 0
        || lifecycle_domain_result > UINT32_MAX) {
        neva_println("B1_LIFECYCLE: FAIL domain");
        sys_exit(1);
    }
    uint32_t lifecycle_domain = (uint32_t)lifecycle_domain_result;
    int64_t empty_event_result = (int64_t)sys_rpc(
        lifecycle_domain, SERVICE_DOMAIN_RPC_DUP_EMPTY_EVENT, 0, 0);
    server = capability_spawn(
        factory, lifecycle_domain, bootstrap_vfs, console, system,
        "test_b1_server", 0xB105U, port, "port", port_rights);
    if (empty_event_result <= 0 || empty_event_result > UINT32_MAX || !server
        || !wait_process_exit(server)
        || sys_event_wait((uint32_t)empty_event_result,
                          NEVA_DEADLINE_INFINITE, 0) != NEVA_STATUS_OK) {
        neva_println("B1_LIFECYCLE: FAIL process exit");
        sys_exit(1);
    }
    NevaDomainInfoV1 domain_info;
    if ((NevaStatus)(int64_t)sys_rpc(
            lifecycle_domain, SERVICE_DOMAIN_RPC_QUERY,
            (uint64_t)(uintptr_t)&domain_info, sizeof(domain_info))
            != NEVA_STATUS_OK
        || domain_info.process_count != 0 || domain_info.reserved_pages != 0
        || domain_info.committed_private_pages != 0
        || domain_info.resident_pages != 0 || domain_info.pinned_pages != 0
        || (NevaStatus)(int64_t)sys_rpc(
               lifecycle_domain, SERVICE_DOMAIN_RPC_TERMINATE, 99,
               NEVA_DEADLINE_INFINITE) != NEVA_STATUS_OK
        || (NevaStatus)(int64_t)sys_rpc(
               lifecycle_domain, SERVICE_DOMAIN_RPC_QUERY,
               (uint64_t)(uintptr_t)&domain_info, sizeof(domain_info))
               != NEVA_STATUS_OK
        || domain_info.state != NEVA_DOMAIN_EMPTY) {
        neva_println("B1_LIFECYCLE: FAIL exact teardown");
        sys_exit(1);
    }
    (void)sys_handle_close((uint32_t)empty_event_result);
    (void)sys_handle_close(lifecycle_domain);
    neva_println("B1_LIFECYCLE: PASS");
    neva_println("B1_SERVICE_PORT: PASS");

    // Monitor loop — keep running as service manager
    while (1) sys_yield();
}
