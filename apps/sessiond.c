//
// sessiond — capability-scoped EL0 user-session manager
//

#include "libneva.h"

#include "named.h"

#define AUTH_SESSION_AUTOLOGIN 2U

static uint32_t startup_handle(const char* name, uint32_t type) {
    NevaStartupHandleV1 record;
    if (neva_startup_find(name, &record) != NEVA_STATUS_OK
        || (type != 0 && record.object_type != type)) {
        return NEVA_INVALID_HANDLE;
    }
    return record.handle;
}

static NevaDomainLimitsV1 session_limits(uint32_t flags) {
    return (NevaDomainLimitsV1){
        .magic = NEVA_DOMAIN_LIMITS_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(NevaDomainLimitsV1),
        .flags = flags,
        .max_processes = 8,
        .max_handles = 128,
        .max_reserved_pages = 1024,
        .max_committed_private_pages = 512,
        .max_resident_pages = 512,
        .max_shared_mapped_pages = 128,
        .max_pinned_pages = 32,
    };
}

static int apply_autologin(uint32_t activation, uint32_t proof) {
    NevaServiceResult authenticated = sys_service_call(
        activation, AUTH_SESSION_AUTOLOGIN, 0, 0, proof, 0,
        NEVA_DEADLINE_INFINITE);
    if (authenticated.status != NEVA_STATUS_OK || !authenticated.handle) {
        return -1;
    }
    uint64_t result = (uint64_t)sys_credential_apply(authenticated.handle);
    if (result != 0) (void)sys_handle_close(authenticated.handle);
    return result == 0 ? 0 : -1;
}

static uint32_t create_catalog(uint32_t factory) {
    NevaServicePortCreateV1 create = {
        .magic = NEVA_SERVICE_PORT_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(create),
        .queue_limit = 4,
        .inflight_limit = 4,
        .interface_id = NEVA_USER_CATALOG_INTERFACE_BASE + neva_geteuid(),
    };
    int64_t port = (int64_t)sys_rpc(
        factory, PROCESS_FACTORY_RPC_CREATE_SERVICE_PORT,
        (uint64_t)(uintptr_t)&create, sizeof(create));
    return port > 0 && port <= UINT32_MAX ? (uint32_t)port : 0;
}

static uint32_t bind_catalog(uint32_t port, uint32_t manager_domain) {
    NevaServicePortBindV1 bind = {
        .magic = NEVA_SERVICE_BIND_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(bind),
        .expected_generation = 1,
        .domain_handle = manager_domain,
    };
    int64_t binding = (int64_t)sys_rpc(
        port, SERVICE_PORT_RPC_BIND, (uint64_t)(uintptr_t)&bind, sizeof(bind));
    return binding > 0 && binding <= UINT32_MAX ? (uint32_t)binding : 0;
}

static uint32_t mint_catalog(uint32_t port) {
    NevaRemoteMintV1 mint = {
        .magic = NEVA_REMOTE_MINT_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(mint),
        .rights = neva_named_method_mask(NAMED_RPC_LOOKUP)
            | neva_named_method_mask(NAMED_RPC_COUNT),
        .interface_id = NEVA_USER_CATALOG_INTERFACE_BASE + neva_geteuid(),
    };
    int64_t remote = (int64_t)sys_rpc(
        port, SERVICE_PORT_RPC_MINT_REMOTE,
        (uint64_t)(uintptr_t)&mint, sizeof(mint));
    return remote > 0 && remote <= UINT32_MAX ? (uint32_t)remote : 0;
}

static int append_binding(uint8_t* blob, uint16_t index, uint32_t source,
                          uint32_t rights, const char* name,
                          uint32_t* name_cursor) {
    size_t length = strlen(name);
    if (length == 0 || length > NEVA_BOOTSTRAP_NAME_MAX) return -1;
    NevaSpawnSpecV1* spec = (NevaSpawnSpecV1*)blob;
    NevaSpawnHandleV1* bindings =
        (NevaSpawnHandleV1*)(blob + spec->bindings_offset);
    memcpy(blob + *name_cursor, name, length);
    bindings[index] = (NevaSpawnHandleV1){
        .source_handle = source,
        .requested_rights = rights,
        .transfer = NEVA_SPAWN_TRANSFER_COPY,
        .name_length = (uint16_t)length,
        .name_offset = *name_cursor,
    };
    *name_cursor += (uint32_t)length;
    return 0;
}

static int64_t spawn_shell(uint32_t factory, uint32_t executable,
                           uint32_t domain, uint32_t console,
                           uint32_t system, uint32_t root,
                           uint32_t catalog) {
    uint8_t blob[NEVA_SPAWN_SPEC_MAX_BYTES] = { 0 };
    NevaSpawnSpecV1* spec = (NevaSpawnSpecV1*)blob;
    *spec = (NevaSpawnSpecV1){
        .magic = NEVA_SPAWN_SPEC_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .header_size = sizeof(*spec),
        .executable_handle = executable,
        .domain_handle = domain,
        .arguments_offset = sizeof(*spec),
        .bindings_offset = sizeof(*spec),
        .binding_count = 4,
        .unit_id = 1,
        .instance_generation = 1,
    };
    uint32_t cursor = sizeof(*spec)
        + spec->binding_count * sizeof(NevaSpawnHandleV1);
    spec->names_offset = cursor;
    if (append_binding(blob, 0, console,
                       HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
                           | HANDLE_RIGHT_RPC,
                       "console", &cursor) < 0
        || append_binding(blob, 1, system,
                          HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC,
                          "system", &cursor) < 0
        || append_binding(blob, 2, root,
                          HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC
                              | HANDLE_RIGHT_INSPECT,
                          "fs.root", &cursor) < 0
        || append_binding(blob, 3, catalog,
                          HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC,
                          "catalog", &cursor) < 0) {
        return NEVA_STATUS_BAD_STATE;
    }
    spec->names_length = cursor - spec->names_offset;
    spec->total_size = cursor;
    return sys_factory_spawn(factory, blob, cursor);
}

static int64_t foreign_domain_probe(uint32_t factory, uint32_t executable,
                                    uint32_t manager_domain) {
    NevaSpawnSpecV1 spec = {
        .magic = NEVA_SPAWN_SPEC_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .header_size = sizeof(spec),
        .total_size = sizeof(spec),
        .executable_handle = executable,
        .domain_handle = manager_domain,
        .arguments_offset = sizeof(spec),
        .bindings_offset = sizeof(spec),
        .names_offset = sizeof(spec),
        .unit_id = 1,
        .instance_generation = 1,
    };
    return sys_factory_spawn(factory, &spec, sizeof(spec));
}

static void serve_catalog(uint32_t binding, uint32_t catalog,
                          uint32_t system) {
    uint64_t now = sys_rpc(system, SYSTEM_RPC_UPTIME, 0, 0);
    NevaServiceInvocation call = sys_service_recv(
        binding, (now + 1U) * 1000000ULL);
    if (call.status != NEVA_STATUS_OK) return;
    if (call.method == NAMED_RPC_COUNT) {
        (void)sys_service_reply(binding, call.invocation, 1, 0);
        return;
    }
    int own = call.method == NAMED_RPC_LOOKUP
        && call.payload_length == 0 && call.arg0 == neva_geteuid();
    if (!own) {
        (void)sys_service_reply(
            binding, call.invocation,
            (uint64_t)(int64_t)NEVA_STATUS_ACCESS_DENIED, 0);
        return;
    }
    uint32_t duplicate = sys_handle_dup(
        catalog, HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC
                     | HANDLE_RIGHT_TRANSFER);
    NevaStatus status = duplicate ? sys_service_reply(
        binding, call.invocation, NEVA_STATUS_OK, duplicate)
        : NEVA_STATUS_NO_MEMORY;
    if (duplicate && status != NEVA_STATUS_OK) (void)sys_handle_close(duplicate);
}

void main(void) {
    uint32_t factory = startup_handle(
        "factory", NEVA_OBJECT_TYPE_PROCESS_FACTORY);
    uint32_t executable = startup_handle("session.exec", NEVA_OBJECT_TYPE_FILE);
    uint32_t console = startup_handle("console", 0);
    uint32_t system = startup_handle("system", 0);
    uint32_t root = startup_handle(
        "fs.root", NEVA_OBJECT_TYPE_NAMESPACE_VIEW);
    uint32_t auth = startup_handle("auth", NEVA_OBJECT_TYPE_REMOTE_OBJECT);
    uint32_t proof = startup_handle(
        "autologin", NEVA_OBJECT_TYPE_REMOTE_OBJECT);
    uint32_t manager_domain = startup_handle(
        "domain", NEVA_OBJECT_TYPE_SERVICE_DOMAIN);
    NevaStartupHandleV1 forbidden;
    NevaDomainLimitsV1 limits = session_limits(0);
    if (!factory || !executable || !console || !system || !root || !auth
        || !proof || !manager_domain
        || neva_startup_find("bundle", &forbidden) != NEVA_STATUS_NOT_FOUND
        || neva_startup_find("credential", &forbidden)
               != NEVA_STATUS_NOT_FOUND
        || sys_factory_create_domain(factory, &limits)
               != NEVA_STATUS_ACCESS_DENIED
        || apply_autologin(auth, proof) < 0 || neva_geteuid() != 1000) {
        neva_println("B8_SESSION_MANAGER: FAIL bootstrap/auth boundary");
        sys_exit(1);
    }

    NevaDomainLimitsV1 critical = session_limits(NEVA_DOMAIN_FLAG_CRITICAL);
    int64_t critical_result = sys_factory_create_domain(factory, &critical);
    int64_t domain_result = sys_factory_create_domain(factory, &limits);
    if (critical_result != NEVA_STATUS_INVALID_ARGUMENT
        || domain_result <= 0 || domain_result > UINT32_MAX
        || foreign_domain_probe(factory, executable, manager_domain)
               != NEVA_STATUS_ACCESS_DENIED) {
        neva_println("B8_SESSION_MANAGER: FAIL factory scope");
        sys_exit(1);
    }
    uint32_t domain = (uint32_t)domain_result;
    uint32_t port = create_catalog(factory);
    uint32_t binding = port ? bind_catalog(port, manager_domain) : 0;
    uint32_t catalog = port ? mint_catalog(port) : 0;
    int64_t empty_result = domain ? (int64_t)sys_rpc(
        domain, SERVICE_DOMAIN_RPC_DUP_EMPTY_EVENT, 0, 0) : 0;
    if (!port || !binding || !catalog || empty_result <= 0
        || empty_result > UINT32_MAX) {
        neva_println("B8_SESSION_MANAGER: FAIL catalog/domain setup");
        sys_exit(1);
    }
    uint32_t empty_event = (uint32_t)empty_result;
    int64_t process_result = spawn_shell(
        factory, executable, domain, console, system, root, catalog);
    if (process_result <= 0 || process_result > UINT32_MAX) {
        neva_println("B8_SESSION_MANAGER: FAIL shell spawn");
        sys_exit(1);
    }
    uint32_t process = (uint32_t)process_result;
    int64_t exit_result = (int64_t)sys_rpc(
        process, PROCESS_RPC_DUP_EXIT_EVENT, 0, 0);
    NevaProcessInfoV1 info;
    NevaProcessJobInfoV1 job_info;
    if (exit_result <= 0 || exit_result > UINT32_MAX
        || (NevaStatus)(int64_t)sys_rpc(
               process, PROCESS_RPC_QUERY_JOB_CONTROL,
               (uint64_t)(uintptr_t)&job_info, sizeof(job_info) - 1U)
               != NEVA_STATUS_INVALID_ARGUMENT
        || (NevaStatus)(int64_t)sys_rpc5(
               process, PROCESS_RPC_QUERY_JOB_CONTROL,
               (uint64_t)(uintptr_t)&job_info, sizeof(job_info), 1)
               != NEVA_STATUS_INVALID_ARGUMENT
        || (NevaStatus)(int64_t)sys_rpc(
               process, PROCESS_RPC_QUERY, (uint64_t)(uintptr_t)&info,
               sizeof(info)) != NEVA_STATUS_OK
        || (NevaStatus)(int64_t)sys_rpc(
               process, PROCESS_RPC_QUERY_JOB_CONTROL,
               (uint64_t)(uintptr_t)&job_info, sizeof(job_info))
               != NEVA_STATUS_OK
        || job_info.magic != NEVA_PROCESS_JOB_INFO_MAGIC
        || job_info.version != NEVA_JOB_CONTROL_ABI_VERSION
        || job_info.size != sizeof(job_info)
        || job_info.process_id != info.process_id
        || job_info.process_generation != info.generation
        || job_info.state != info.state || job_info.state_sequence == 0
        || job_info.last_transition != NEVA_PROCESS_TRANSITION_RUNNING
        || job_info.job_control_id != 0 || job_info.session_id != 0
        || job_info.process_group_id != 0
        || job_info.process_group_generation != 0 || job_info.flags != 0
        || info.euid != 1000) {
        neva_println("B8_SESSION_MANAGER: FAIL child identity");
        sys_exit(1);
    }
    uint32_t exit_event = (uint32_t)exit_result;
    neva_println("B8_FACTORY_SCOPE: non-root/owned-domain limits PASS");
    neva_println("B8_SESSION_READY: uid-scoped manager/catalog PASS");
    neva_println("C7_PROCESS_CAPABILITY: generation/sequence query PASS");

    while (sys_event_wait(exit_event, 0, EVENT_WAIT_NONBLOCK)
           == NEVA_STATUS_WOULD_BLOCK) {
        serve_catalog(binding, catalog, system);
    }

    if ((NevaStatus)(int64_t)sys_rpc(
            domain, SERVICE_DOMAIN_RPC_TERMINATE, 0, 0) != NEVA_STATUS_OK
        || sys_event_wait(empty_event, NEVA_DEADLINE_INFINITE, 0)
               != NEVA_STATUS_OK) {
        neva_println("B8_SESSION_TEARDOWN: FAIL");
        sys_exit(1);
    }
    NevaDomainInfoV1 domain_info;
    if ((NevaStatus)(int64_t)sys_rpc(
            domain, SERVICE_DOMAIN_RPC_QUERY,
            (uint64_t)(uintptr_t)&domain_info, sizeof(domain_info))
            != NEVA_STATUS_OK
        || domain_info.state != NEVA_DOMAIN_EMPTY
        || domain_info.process_count != 0) {
        neva_println("B8_SESSION_TEARDOWN: FAIL accounting");
        sys_exit(1);
    }
    neva_println("B8_SESSION_TEARDOWN: capability/event cleanup PASS");
    sys_exit(0);
}
