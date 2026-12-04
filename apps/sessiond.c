//
// sessiond — capability-scoped EL0 user-session manager
//

#include "libneva.h"

#include "named.h"
#include "session_control.h"

#define AUTH_SESSION_AUTOLOGIN 2U
#define INITD_CONTROL_READY 1U

// Kept separately from the initial session leader. A pipeline or dash may own
// the UART while nsh waits; restoring nsh would steal that job's terminal.
static uint32_t g_foreground_group;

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
        .max_processes = 16,
        .max_handles = 256,
        .max_reserved_pages = 16384,
        .max_committed_private_pages = 2048,
        .max_resident_pages = 4096,
        .max_shared_mapped_pages = 512,
        .max_pinned_pages = 128,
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

static uint32_t bind_catalog(uint32_t port, uint32_t manager_domain,
                             uint32_t expected_generation) {
    NevaServicePortBindV1 bind = {
        .magic = NEVA_SERVICE_BIND_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(bind),
        .expected_generation = expected_generation,
        .domain_handle = manager_domain,
    };
    int64_t binding = (int64_t)sys_rpc(
        port, SERVICE_PORT_RPC_BIND, (uint64_t)(uintptr_t)&bind, sizeof(bind));
    return binding > 0 && binding <= UINT32_MAX ? (uint32_t)binding : 0;
}

static uint32_t g_tty_controller;

static uint32_t mint_catalog(uint32_t port) {
    NevaRemoteMintV1 mint = {
        .magic = NEVA_REMOTE_MINT_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(mint),
        .rights = neva_named_method_mask(NAMED_RPC_LOOKUP)
            | neva_named_method_mask(NAMED_RPC_COUNT)
            | neva_session_control_method_mask(SESSION_CONTROL_RPC_GETPGRP)
            | neva_session_control_method_mask(SESSION_CONTROL_RPC_GETPGID)
            | neva_session_control_method_mask(SESSION_CONTROL_RPC_GETSID)
            | neva_session_control_method_mask(SESSION_CONTROL_RPC_SETPGID)
            | neva_session_control_method_mask(SESSION_CONTROL_RPC_SETSID)
            | neva_session_control_method_mask(SESSION_CONTROL_RPC_KILLPG)
            | neva_session_control_method_mask(SESSION_CONTROL_RPC_CREATE_JOB)
            | neva_session_control_method_mask(
                  SESSION_CONTROL_RPC_DUP_OWN_GROUP)
            | neva_session_control_method_mask(SESSION_CONTROL_RPC_JOIN_JOB)
            | neva_session_control_method_mask(SESSION_CONTROL_RPC_SET_FOREGROUND)
            | neva_session_control_method_mask(SESSION_CONTROL_RPC_DUP_TTY_CONTROLLER),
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
                           uint32_t catalog, uint32_t tty, uint32_t ready,
                           uint32_t tcpip) {
    uint8_t blob[NEVA_SPAWN_SPEC_MAX_BYTES] = { 0 };
    NevaSpawnSpecV1* spec = (NevaSpawnSpecV1*)blob;
    uint16_t count = tcpip ? 8 : 7;
    *spec = (NevaSpawnSpecV1){
        .magic = NEVA_SPAWN_SPEC_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .header_size = sizeof(*spec),
        .executable_handle = executable,
        .domain_handle = domain,
        .arguments_offset = sizeof(*spec),
        .bindings_offset = sizeof(*spec),
        .binding_count = count,
        .flags = NEVA_SPAWN_FLAG_START_SUSPENDED,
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
                          "catalog", &cursor) < 0
        || append_binding(blob, 4, executable,
                          HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC
                              | HANDLE_RIGHT_EXECUTE
                              | HANDLE_RIGHT_EXECUTE_MAP,
                          "self.exec", &cursor) < 0
        || append_binding(blob, 5, tty,
                          HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC
                              | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_TRANSFER,
                          "tty", &cursor) < 0
        || append_binding(blob, 6, ready, HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC,
                          "boot.ready", &cursor) < 0
        || (tcpip && append_binding(blob, 7, tcpip,
                                    HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC,
                                    "tcpip", &cursor) < 0)) {
        return NEVA_STATUS_BAD_STATE;
    }
    spec->names_length = cursor - spec->names_offset;
    spec->total_size = cursor;
    return sys_factory_spawn(factory, blob, cursor);
}

static int64_t spawn_sshd_launcher(uint32_t factory, uint32_t executable,
                                   uint32_t domain, uint32_t console,
                                   uint32_t system, uint32_t root,
                                   uint32_t catalog, uint32_t tcpip,
                                   uint32_t auth) {
    static const char argv0[] = "sshd-launch";
    uint8_t blob[NEVA_SPAWN_SPEC_MAX_BYTES] = { 0 };
    NevaSpawnSpecV1* spec = (NevaSpawnSpecV1*)blob;
    uint16_t count = 7;
    *spec = (NevaSpawnSpecV1){
        .magic = NEVA_SPAWN_SPEC_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .header_size = sizeof(*spec),
        .executable_handle = executable,
        .domain_handle = domain,
        .arguments_offset = sizeof(*spec),
        .arguments_length = sizeof(argv0),
        .argument_count = 1,
        .bindings_offset = sizeof(*spec) + sizeof(argv0),
        .binding_count = count,
        .flags = NEVA_SPAWN_FLAG_START_SUSPENDED,
        .unit_id = 1,
        .instance_generation = 1,
    };
    memcpy(blob + spec->arguments_offset, argv0, sizeof(argv0));
    uint32_t cursor = spec->bindings_offset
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
                          "catalog", &cursor) < 0
        || append_binding(blob, 4, executable,
                          HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC
                              | HANDLE_RIGHT_EXECUTE
                              | HANDLE_RIGHT_EXECUTE_MAP,
                          "self.exec", &cursor) < 0
        || append_binding(blob, 5, tcpip,
                          HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC,
                          "tcpip", &cursor) < 0
        || append_binding(blob, 6, auth,
                          HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC,
                          "auth", &cursor) < 0) {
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

static int valid_session_caller(const NevaServiceInvocation* call,
                                const NevaProcessInfoV1* process_info) {
    return call->caller_pid == process_info->process_id
        && call->payload_length == 0 && call->handle == 0
        && call->second_handle == 0;
}

static int valid_session_member(const NevaServiceInvocation* call,
                                uint32_t job_control,
                                const NevaProcessGroupInfoV1* group_info) {
    if (!call || !job_control || !group_info || call->caller_pid == 0
        || call->payload_length != 0) {
        return 0;
    }
    int64_t member_group = (int64_t)sys_rpc(
        job_control, JOB_CONTROL_RPC_DUP_MEMBER_GROUP,
        call->caller_pid, group_info->session_id);
    if (member_group <= 0 || member_group > UINT32_MAX) return 0;
    (void)sys_handle_close((uint32_t)member_group);
    return 1;
}

static uint32_t duplicate_member_group_admin(
        uint32_t job_control, uint32_t process_id, uint64_t session_id,
        NevaProcessGroupInfoV1* info) {
    if (!job_control || !process_id || !session_id || !info) return 0;
    int64_t selected = (int64_t)sys_rpc(
        job_control, JOB_CONTROL_RPC_DUP_MEMBER_GROUP,
        process_id, session_id);
    if (selected <= 0 || selected > UINT32_MAX) return 0;
    uint32_t inspect = (uint32_t)selected;
    if ((NevaStatus)(int64_t)sys_rpc(
            inspect, PROCESS_GROUP_RPC_QUERY,
            (uint64_t)(uintptr_t)info, sizeof(*info)) != NEVA_STATUS_OK) {
        (void)sys_handle_close(inspect);
        return 0;
    }
    int64_t recovered = (int64_t)sys_rpc(
        job_control, JOB_CONTROL_RPC_RECOVER_GROUP,
        inspect, info->generation);
    (void)sys_handle_close(inspect);
    return recovered > 0 && recovered <= UINT32_MAX
        ? (uint32_t)recovered : 0;
}

static uint32_t duplicate_tty_state_event(uint32_t tty) {
    NevaServiceResult result = sys_service_call(
        tty, PTY_SLAVE_RPC_DUP_STATE_EVENT, 0, 0, 0, 0,
        NEVA_DEADLINE_INFINITE);
    return result.status == NEVA_STATUS_OK ? result.handle : 0;
}

static int restore_tty_after_restart(uint32_t tty,
                                     uint32_t* state_event) {
    if (!state_event) return -1;
    NevaStatus status = *state_event
        ? sys_event_wait(*state_event, 0, EVENT_WAIT_NONBLOCK | EVENT_WAIT_PEEK)
        : NEVA_STATUS_PEER_RESTARTED;
    // This is a lifecycle observer, not a terminal reader. Consuming a shared
    // readiness token here can strand input between the reader's query/wait.
    if (status == NEVA_STATUS_OK || status == NEVA_STATUS_WOULD_BLOCK) return 0;
    if (status != NEVA_STATUS_PEER_RESTARTED
        && status != NEVA_STATUS_PEER_CLOSED
        && status != NEVA_STATUS_CANCELLED) return -1;
    if (*state_event) (void)sys_handle_close(*state_event);
    *state_event = 0;
    status = neva_tty_set_foreground(tty, g_foreground_group);
    // If the old foreground exited, allow the queued shell request to return
    // ownership to its live group. Keep the UART closed until that succeeds.
    if (status == NEVA_STATUS_STALE || status == NEVA_STATUS_INVALID_ARGUMENT
        || status == NEVA_STATUS_PEER_RESTARTED) return 0;
    if (status != NEVA_STATUS_OK) return -1;
    *state_event = duplicate_tty_state_event(tty);
    if (!*state_event) return -1;
    neva_println("C8_TTY_RESTART: foreground authority restored PASS");
    return 1;
}

static NevaStatus foreground_change_access(uint32_t job_control, uint64_t session_id, uint32_t pid) {
    NevaProcessGroupInfoV1 foreground;
    if (g_foreground_group
        && (NevaStatus)(int64_t)sys_rpc(g_foreground_group, PROCESS_GROUP_RPC_QUERY,
               (uintptr_t)&foreground, sizeof(foreground)) == NEVA_STATUS_OK
        && (NevaStatus)(int64_t)sys_rpc(g_foreground_group, PROCESS_GROUP_RPC_CONTAINS_PROCESS,
               pid, foreground.generation) == NEVA_STATUS_OK) return NEVA_STATUS_OK;
    int64_t own = (int64_t)sys_rpc(job_control, JOB_CONTROL_RPC_DUP_MEMBER_GROUP, pid, session_id);
    if (own <= 0 || own > UINT32_MAX) return NEVA_STATUS_ACCESS_DENIED;
    NevaStatus status = (NevaStatus)(int64_t)sys_rpc((uint32_t)own,
        PROCESS_GROUP_RPC_SIGNAL_IF_MEMBER_UNMASKED, pid, SIGTTOU);
    (void)sys_handle_close((uint32_t)own);
    return status == NEVA_STATUS_WOULD_BLOCK ? NEVA_STATUS_OK
        : status == NEVA_STATUS_OK ? NEVA_STATUS_INTERRUPTED : status;
}

static int serve_catalog(uint32_t binding, uint32_t catalog, uint32_t system,
                         uint32_t group, uint32_t job_control, uint32_t tty,
                         const NevaProcessInfoV1* process_info,
                         const NevaProcessGroupInfoV1* group_info) {
    uint64_t now = sys_rpc(system, SYSTEM_RPC_UPTIME, 0, 0);
    NevaServiceInvocation call = sys_service_recv(
        binding, (now + 1U) * 1000000ULL);
    if (call.status != NEVA_STATUS_OK) return 0;
    if (call.method == SESSION_CONTROL_RPC_DUP_TTY_CONTROLLER) {
        NevaProcessGroupInfoV1 own;
        NevaStatus status = call.handle && !call.second_handle && !call.payload_length
            && !call.arg0 && !call.arg1 ? (NevaStatus)(int64_t)sys_rpc(call.handle,
                PROCESS_GROUP_RPC_QUERY, (uintptr_t)&own, sizeof(own)) : NEVA_STATUS_INVALID_ARGUMENT;
        if (status == NEVA_STATUS_OK) status = own.job_control_id == group_info->job_control_id
            ? (NevaStatus)(int64_t)sys_rpc(call.handle, PROCESS_GROUP_RPC_CONTAINS_PROCESS,
                call.caller_pid, own.generation) : NEVA_STATUS_ACCESS_DENIED;
        NevaServiceResult result = status == NEVA_STATUS_OK
            ? sys_service_call(g_tty_controller, TTY_CONTROLLER_RPC_DUP_CLIENT,
                0, 0, 0, 0, NEVA_DEADLINE_INFINITE) : (NevaServiceResult){ .status = status };
        status = sys_service_reply(binding, call.invocation, (uint64_t)(int64_t)result.status,
            result.handle);
        if (status != NEVA_STATUS_OK && result.handle) (void)sys_handle_close(result.handle);
        if (call.handle) (void)sys_handle_close(call.handle);
        if (call.second_handle) (void)sys_handle_close(call.second_handle);
        return 0;
    }
    if (call.method == SESSION_CONTROL_RPC_SET_FOREGROUND) {
        NevaProcessGroupInfoV1 target;
        NevaStatus status = valid_session_member(&call, job_control, group_info)
            && call.handle && !call.second_handle && call.arg0 > 0 && call.arg0 <= UINT32_MAX
            && call.arg1 == group_info->session_id
            ? (NevaStatus)(int64_t)sys_rpc(call.handle, PROCESS_GROUP_RPC_VALIDATE_SIGNAL_AUTHORITY,
                  call.arg0, call.arg1) : NEVA_STATUS_ACCESS_DENIED;
        if (status == NEVA_STATUS_OK) status = (NevaStatus)(int64_t)sys_rpc(
            call.handle, PROCESS_GROUP_RPC_QUERY, (uint64_t)(uintptr_t)&target, sizeof(target));
        if (status == NEVA_STATUS_OK
            && (target.generation != call.arg0 || target.session_id != group_info->session_id
                || target.job_control_id != group_info->job_control_id)) status = NEVA_STATUS_ACCESS_DENIED;
        if (status == NEVA_STATUS_OK) {
            status = foreground_change_access(job_control, group_info->session_id, call.caller_pid);
        }
        int64_t recovered = status == NEVA_STATUS_OK ? (int64_t)sys_rpc(
            job_control, JOB_CONTROL_RPC_RECOVER_GROUP, call.handle, target.generation) : 0;
        uint32_t retained = recovered > 0 && recovered <= UINT32_MAX ? (uint32_t)recovered : 0;
        if (status == NEVA_STATUS_OK && !retained) status = NEVA_STATUS_ACCESS_DENIED;
        if (status == NEVA_STATUS_OK) {
            status = tty ? neva_tty_set_foreground(tty, retained) : NEVA_STATUS_NOT_FOUND;
        }
        if (status == NEVA_STATUS_OK) {
            if (g_foreground_group) (void)sys_handle_close(g_foreground_group);
            g_foreground_group = retained;
            retained = 0;
        }
        if (retained) (void)sys_handle_close(retained);
        if (call.handle) (void)sys_handle_close(call.handle);
        if (call.second_handle) (void)sys_handle_close(call.second_handle);
        (void)sys_service_reply(binding, call.invocation, (uint64_t)(int64_t)status, 0);
        return 0;
    }
    if (call.method == NAMED_RPC_COUNT) {
        (void)sys_service_reply(binding, call.invocation, 1, 0);
        return 0;
    }
    if (call.method == SESSION_CONTROL_RPC_DUP_OWN_GROUP) {
        int64_t group_result = call.payload_length == 0 && !call.handle
                && !call.second_handle && call.arg0 == 0 && call.arg1 == 0
            ? (int64_t)sys_rpc(
                  job_control, JOB_CONTROL_RPC_DUP_MEMBER_GROUP,
                  call.caller_pid, group_info->session_id)
            : NEVA_STATUS_ACCESS_DENIED;
        uint32_t duplicate = group_result > 0 && group_result <= UINT32_MAX
            ? (uint32_t)group_result : NEVA_INVALID_HANDLE;
        NevaStatus status = duplicate ? sys_service_reply(
            binding, call.invocation, NEVA_STATUS_OK, duplicate)
            : sys_service_reply(
                  binding, call.invocation,
                  (uint64_t)(int64_t)(group_result < 0
                      ? group_result : NEVA_STATUS_ACCESS_DENIED), 0);
        if (duplicate && status != NEVA_STATUS_OK) {
            (void)sys_handle_close(duplicate);
        }
        return 0;
    }
    if (call.method == SESSION_CONTROL_RPC_CREATE_JOB) {
        NevaStatus status = valid_session_member(&call, job_control, group_info)
                && call.payload_length == 0 && call.handle
                && call.second_handle == 0
            ? NEVA_STATUS_OK : NEVA_STATUS_ACCESS_DENIED;
        NevaProcessInfoV1 child_info;
        if (status == NEVA_STATUS_OK
            && ((NevaStatus)(int64_t)sys_rpc(
                    call.handle, PROCESS_RPC_QUERY,
                    (uint64_t)(uintptr_t)&child_info, sizeof(child_info))
                    != NEVA_STATUS_OK
                || child_info.parent_process_id != call.caller_pid
                || (child_info.state != NEVA_PROCESS_STOPPED
                    && child_info.state != NEVA_PROCESS_SUSPENDED))) {
            status = NEVA_STATUS_ACCESS_DENIED;
        }
        NevaProcessGroupInfoV1 inherited_info;
        uint32_t inherited = status == NEVA_STATUS_OK
            ? duplicate_member_group_admin(
                  job_control, child_info.process_id,
                  group_info->session_id, &inherited_info)
            : NEVA_INVALID_HANDLE;
        if (!inherited) status = NEVA_STATUS_BAD_STATE;
        if (status == NEVA_STATUS_OK) {
            NevaProcessGroupMemberV1 leave = {
                .magic = NEVA_PROCESS_GROUP_MEMBER_MAGIC,
                .version = NEVA_JOB_CONTROL_ABI_VERSION,
                .size = sizeof(leave),
                .process_handle = call.handle,
                .group_handle = inherited,
                .expected_process_generation = child_info.generation,
                .expected_group_generation = inherited_info.generation,
            };
            status = (NevaStatus)(int64_t)sys_rpc(
                job_control, JOB_CONTROL_RPC_LEAVE,
                (uint64_t)(uintptr_t)&leave, sizeof(leave));
        }
        if (inherited) (void)sys_handle_close(inherited);
        uint32_t job_group = NEVA_INVALID_HANDLE;
        if (status == NEVA_STATUS_OK) {
            NevaProcessGroupCreateV1 create = {
                .magic = NEVA_PROCESS_GROUP_CREATE_MAGIC,
                .version = NEVA_JOB_CONTROL_ABI_VERSION,
                .size = sizeof(create),
                .leader_process_handle = call.handle,
                .session_id = group_info->session_id,
            };
            int64_t result = (int64_t)sys_rpc(
                job_control, JOB_CONTROL_RPC_CREATE_GROUP,
                (uint64_t)(uintptr_t)&create, sizeof(create));
            if (result > 0 && result <= UINT32_MAX) {
                job_group = (uint32_t)result;
            } else {
                status = (NevaStatus)result;
            }
        }
        NevaStatus reply = sys_service_reply(
            binding, call.invocation, (uint64_t)(int64_t)status, job_group);
        if (job_group && reply != NEVA_STATUS_OK) {
            (void)sys_handle_close(job_group);
        }
        return 0;
    }
    if (call.method == SESSION_CONTROL_RPC_JOIN_JOB) {
        NevaStatus status = valid_session_member(&call, job_control, group_info)
                && call.payload_length == 0 && call.handle
                && !call.second_handle && call.arg0 > 0
                && call.arg0 <= UINT32_MAX && call.arg1 == 0
            ? NEVA_STATUS_OK : NEVA_STATUS_ACCESS_DENIED;
        NevaProcessInfoV1 child_info;
        NevaProcessGroupInfoV1 target_info;
        uint32_t target_group = status == NEVA_STATUS_OK
            ? duplicate_member_group_admin(
                  job_control, (uint32_t)call.arg0,
                  group_info->session_id, &target_info)
            : NEVA_INVALID_HANDLE;
        if (status == NEVA_STATUS_OK
            && ((NevaStatus)(int64_t)sys_rpc(
                    call.handle, PROCESS_RPC_QUERY,
                    (uint64_t)(uintptr_t)&child_info, sizeof(child_info))
                    != NEVA_STATUS_OK
                || child_info.parent_process_id != call.caller_pid
                || child_info.state != NEVA_PROCESS_SUSPENDED
                || !target_group
                || target_info.session_id != group_info->session_id)) {
            status = NEVA_STATUS_ACCESS_DENIED;
        }
        NevaProcessGroupInfoV1 inherited_info;
        uint32_t inherited = status == NEVA_STATUS_OK
            ? duplicate_member_group_admin(
                  job_control, child_info.process_id,
                  group_info->session_id, &inherited_info)
            : NEVA_INVALID_HANDLE;
        if (!inherited) status = NEVA_STATUS_BAD_STATE;
        if (status == NEVA_STATUS_OK) {
            NevaProcessGroupMemberV1 leave = {
                .magic = NEVA_PROCESS_GROUP_MEMBER_MAGIC,
                .version = NEVA_JOB_CONTROL_ABI_VERSION,
                .size = sizeof(leave),
                .process_handle = call.handle,
                .group_handle = inherited,
                .expected_process_generation = child_info.generation,
                .expected_group_generation = inherited_info.generation,
            };
            status = (NevaStatus)(int64_t)sys_rpc(
                job_control, JOB_CONTROL_RPC_LEAVE,
                (uint64_t)(uintptr_t)&leave, sizeof(leave));
        }
        if (inherited) (void)sys_handle_close(inherited);
        if (status == NEVA_STATUS_OK) {
            NevaProcessGroupMemberV1 join = {
                .magic = NEVA_PROCESS_GROUP_MEMBER_MAGIC,
                .version = NEVA_JOB_CONTROL_ABI_VERSION,
                .size = sizeof(join),
                .process_handle = call.handle,
                .group_handle = target_group,
                .expected_process_generation = child_info.generation,
                .expected_group_generation = target_info.generation,
            };
            status = (NevaStatus)(int64_t)sys_rpc(
                job_control, JOB_CONTROL_RPC_JOIN,
                (uint64_t)(uintptr_t)&join, sizeof(join));
        }
        if (target_group) (void)sys_handle_close(target_group);
        (void)sys_service_reply(
            binding, call.invocation, (uint64_t)(int64_t)status, 0);
        return 0;
    }
    if (call.method >= SESSION_CONTROL_RPC_GETPGRP
        && call.method <= SESSION_CONTROL_RPC_KILLPG) {
        int64_t result = NEVA_STATUS_ACCESS_DENIED;
        if (valid_session_caller(&call, process_info)) {
            uint32_t pid = (uint32_t)call.arg0;
            uint32_t process_group = (uint32_t)call.arg1;
            if (call.method == SESSION_CONTROL_RPC_GETPGRP) {
                result = (int64_t)group_info->process_group_id;
            } else if (call.method == SESSION_CONTROL_RPC_GETPGID) {
                result = pid == 0 || pid == process_info->process_id
                    ? (int64_t)group_info->process_group_id
                    : NEVA_STATUS_NOT_FOUND;
            } else if (call.method == SESSION_CONTROL_RPC_GETSID) {
                result = pid == 0 || pid == process_info->process_id
                    ? (int64_t)group_info->session_id
                    : NEVA_STATUS_NOT_FOUND;
            } else if (call.method == SESSION_CONTROL_RPC_SETPGID) {
                result = (pid == 0 || pid == process_info->process_id)
                        && (process_group == 0
                            || process_group
                                   == (uint32_t)group_info->process_group_id)
                    ? NEVA_STATUS_OK : NEVA_STATUS_ACCESS_DENIED;
            } else if (call.method == SESSION_CONTROL_RPC_SETSID) {
                // The initial shell is already both group and session leader.
                result = NEVA_STATUS_ACCESS_DENIED;
            } else if ((uint32_t)call.arg0
                       == (uint32_t)group_info->process_group_id) {
                result = (int64_t)sys_rpc(
                    group, PROCESS_GROUP_RPC_SIGNAL, call.arg1,
                    group_info->generation);
            }
        }
        (void)sys_service_reply(
            binding, call.invocation, (uint64_t)result, 0);
        return call.method == SESSION_CONTROL_RPC_KILLPG
            && result == NEVA_STATUS_OK;
    }
    int own = call.method == NAMED_RPC_LOOKUP
        && call.payload_length == 0 && call.arg0 == neva_geteuid();
    if (!own) {
        (void)sys_service_reply(
            binding, call.invocation,
            (uint64_t)(int64_t)NEVA_STATUS_ACCESS_DENIED, 0);
        return 0;
    }
    uint32_t duplicate = sys_handle_dup(
        catalog, HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC
                     | HANDLE_RIGHT_TRANSFER);
    NevaStatus status = duplicate ? sys_service_reply(
        binding, call.invocation, NEVA_STATUS_OK, duplicate)
        : NEVA_STATUS_NO_MEMORY;
    if (duplicate && status != NEVA_STATUS_OK) (void)sys_handle_close(duplicate);
    return 0;
}

static int recover_live_session(uint32_t job_control, uint32_t manager_domain,
                                uint32_t system, uint32_t tty) {
    NevaJobControlEnumerateEntryV1 entries[NEVA_PROCESS_GROUP_MAX_MEMBERS] = { 0 };
    NevaJobControlEnumerateV1 enumeration = {
        .magic = NEVA_JOB_CONTROL_ENUMERATE_MAGIC,
        .version = NEVA_JOB_CONTROL_ABI_VERSION,
        .size = sizeof(enumeration),
        .entries_address = (uint64_t)(uintptr_t)entries,
        .capacity = NEVA_PROCESS_GROUP_MAX_MEMBERS,
    };
    if ((NevaStatus)(int64_t)sys_rpc(
            job_control, JOB_CONTROL_RPC_ENUMERATE,
            (uint64_t)(uintptr_t)&enumeration, sizeof(enumeration))
            != NEVA_STATUS_OK) {
        return -1;
    }
    if (enumeration.count == 0) return 0;

    uint32_t leader = UINT32_MAX;
    NevaProcessInfoV1 process_info;
    NevaProcessJobInfoV1 job_info;
    NevaProcessGroupInfoV1 group_info;
    for (uint32_t i = 0; i < enumeration.count; i++) {
        int valid = (NevaStatus)(int64_t)sys_rpc(
                entries[i].process_handle, PROCESS_RPC_QUERY,
                (uint64_t)(uintptr_t)&process_info, sizeof(process_info))
                == NEVA_STATUS_OK
            && (NevaStatus)(int64_t)sys_rpc(
                   entries[i].process_handle,
                   PROCESS_RPC_QUERY_JOB_CONTROL,
                   (uint64_t)(uintptr_t)&job_info, sizeof(job_info))
                   == NEVA_STATUS_OK
            && (NevaStatus)(int64_t)sys_rpc(
                   entries[i].group_handle, PROCESS_GROUP_RPC_QUERY,
                   (uint64_t)(uintptr_t)&group_info, sizeof(group_info))
                   == NEVA_STATUS_OK
            && process_info.process_id == entries[i].process_id
            && process_info.generation == entries[i].process_generation
            && job_info.process_group_id == entries[i].process_group_id
            && job_info.process_group_generation
                   == entries[i].process_group_generation
            && group_info.process_group_id == entries[i].process_group_id
            && group_info.generation == entries[i].process_group_generation;
        if (!valid) return -1;
        if ((entries[i].flags & (NEVA_PROCESS_JOB_FLAG_GROUP_LEADER
                                 | NEVA_PROCESS_JOB_FLAG_SESSION_LEADER))
                == (NEVA_PROCESS_JOB_FLAG_GROUP_LEADER
                    | NEVA_PROCESS_JOB_FLAG_SESSION_LEADER)) {
            leader = i;
        }
    }
    if (leader == UINT32_MAX
        || (int64_t)sys_rpc(
               entries[leader].group_handle, PROCESS_GROUP_RPC_SIGNAL,
               SIGCONT, entries[leader].process_group_generation)
               != -1) {
        return -1;
    }
    int64_t group_result = (int64_t)sys_rpc(
        job_control, JOB_CONTROL_RPC_RECOVER_GROUP,
        entries[leader].group_handle,
        entries[leader].process_group_generation);
    int64_t port_result = (int64_t)sys_rpc(
        job_control, JOB_CONTROL_RPC_DUP_MANAGER_PORT, 0, 0);
    if (group_result <= 0 || group_result > UINT32_MAX
        || port_result <= 0 || port_result > UINT32_MAX) {
        return -1;
    }
    uint32_t group = (uint32_t)group_result;
    uint32_t port = (uint32_t)port_result;
    NevaServicePortInfoV1 port_info;
    if ((NevaStatus)(int64_t)sys_rpc(
            port, SERVICE_PORT_RPC_QUERY, (uint64_t)(uintptr_t)&port_info,
            sizeof(port_info)) != NEVA_STATUS_OK) {
        return -1;
    }
    uint32_t binding = bind_catalog(
        port, manager_domain, port_info.generation);
    uint32_t catalog = binding ? mint_catalog(port) : 0;
    if (!binding || !catalog
        || (NevaStatus)(int64_t)sys_rpc(
               entries[leader].process_handle, PROCESS_RPC_QUERY,
               (uint64_t)(uintptr_t)&process_info, sizeof(process_info))
               != NEVA_STATUS_OK
        || (NevaStatus)(int64_t)sys_rpc(
               group, PROCESS_GROUP_RPC_QUERY,
               (uint64_t)(uintptr_t)&group_info, sizeof(group_info))
               != NEVA_STATUS_OK) {
        return -1;
    }
    NevaProcessGroupInfoV1 foreground;
    NevaServiceResult owner = sys_service_call(tty, PTY_SLAVE_RPC_GET_FOREGROUND_INFO,
        (uint64_t)(uintptr_t)&foreground, 0, 0, sizeof(foreground), NEVA_DEADLINE_INFINITE);
    if (owner.status != NEVA_STATUS_OK) return -1;
    for (uint32_t i = 0; i < enumeration.count; i++) {
        if (entries[i].process_group_id != foreground.process_group_id
            || entries[i].process_group_generation != foreground.generation
            || foreground.session_id != group_info.session_id
            || foreground.job_control_id != group_info.job_control_id) continue;
        int64_t recovered = (int64_t)sys_rpc(job_control, JOB_CONTROL_RPC_RECOVER_GROUP,
            entries[i].group_handle, foreground.generation);
        if (recovered > 0 && recovered <= UINT32_MAX) g_foreground_group = (uint32_t)recovered;
        break;
    }
    if (!g_foreground_group) return -1;
    uint32_t tty_state_event = duplicate_tty_state_event(tty);
    if (!tty_state_event) return -1;
    int64_t event_result = (int64_t)sys_rpc(
        entries[leader].process_handle, PROCESS_RPC_DUP_EXIT_EVENT, 0, 0);
    if (event_result <= 0 || event_result > UINT32_MAX) return -1;
    uint32_t exit_event = (uint32_t)event_result;
    for (uint32_t i = 0; i < enumeration.count; i++) {
        (void)sys_handle_close(entries[i].process_handle);
        (void)sys_handle_close(entries[i].group_handle);
    }
    neva_println(
        "C7_MANAGER_RESTART: retained generation/query-only recovery PASS");
    NevaStatus exit_status;
    while ((exit_status = sys_event_wait(
                exit_event, 0, EVENT_WAIT_NONBLOCK))
           == NEVA_STATUS_WOULD_BLOCK) {
        if (restore_tty_after_restart(
                tty, &tty_state_event) < 0) return -1;
        (void)serve_catalog(
            binding, catalog, system, group, job_control, tty,
            &process_info, &group_info);
    }
    (void)sys_handle_close(exit_event);
    (void)sys_handle_close(tty_state_event);
    if (exit_status != NEVA_STATUS_OK) return -1;
    neva_println("B8_SESSION_TEARDOWN: capability/event cleanup PASS");
    sys_exit(0);
}

static void run_sshd_service(void) {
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
    uint32_t job_control = startup_handle(
        "job.control", NEVA_OBJECT_TYPE_JOB_CONTROL);
    uint32_t tty_control = startup_handle(
        "tty.control", NEVA_OBJECT_TYPE_TTY_CONTROLLER);
    uint32_t tcpip = startup_handle("tcpip", NEVA_OBJECT_TYPE_REMOTE_OBJECT);
    uint32_t control = startup_handle("control", NEVA_OBJECT_TYPE_REMOTE_OBJECT);
    NevaStartupHandleV1 forbidden;
    NevaDomainLimitsV1 limits = session_limits(0);
    if (!factory || !executable || !console || !system || !root || !auth
        || !proof || !manager_domain || !job_control || !tty_control
        || !tcpip || !control
        || neva_startup_find("bundle", &forbidden) != NEVA_STATUS_NOT_FOUND
        || neva_startup_find("credential", &forbidden)
               != NEVA_STATUS_NOT_FOUND
        || apply_autologin(auth, proof) < 0 || neva_geteuid() != 1000) {
        neva_println("sshd.service: FAIL bootstrap/auth boundary");
        sys_exit(1);
    }

    g_tty_controller = tty_control;
    int64_t domain_result = sys_factory_create_domain(factory, &limits);
    if (domain_result <= 0 || domain_result > UINT32_MAX) {
        neva_println("sshd.service: FAIL domain create");
        sys_exit(1);
    }
    uint32_t domain = (uint32_t)domain_result;
    uint32_t port = create_catalog(factory);
    uint32_t binding = port ? bind_catalog(port, manager_domain, 1) : 0;
    uint32_t catalog = port ? mint_catalog(port) : 0;
    int64_t empty_result = (int64_t)sys_rpc(
        domain, SERVICE_DOMAIN_RPC_DUP_EMPTY_EVENT, 0, 0);
    uint64_t catalog_interface = NEVA_USER_CATALOG_INTERFACE_BASE
        + neva_geteuid();
    NevaStatus port_registration = port ? (NevaStatus)(int64_t)sys_rpc(
        job_control, JOB_CONTROL_RPC_REGISTER_MANAGER_PORT, port,
        catalog_interface) : NEVA_STATUS_BAD_STATE;
    if (!port || !binding || !catalog
        || port_registration != NEVA_STATUS_OK || empty_result <= 0
        || empty_result > UINT32_MAX) {
        neva_println("sshd.service: FAIL catalog/domain setup");
        sys_exit(1);
    }
    uint32_t empty_event = (uint32_t)empty_result;
    int64_t process_result = spawn_sshd_launcher(
        factory, executable, domain, console, system, root, catalog,
        tcpip, auth);
    if (process_result <= 0 || process_result > UINT32_MAX) {
        neva_println("sshd.service: FAIL launcher spawn");
        sys_exit(1);
    }
    uint32_t process = (uint32_t)process_result;
    int64_t exit_result = (int64_t)sys_rpc(
        process, PROCESS_RPC_DUP_EXIT_EVENT, 0, 0);
    NevaProcessInfoV1 info;
    if (exit_result <= 0 || exit_result > UINT32_MAX
        || (NevaStatus)(int64_t)sys_rpc(
               process, PROCESS_RPC_QUERY, (uint64_t)(uintptr_t)&info,
               sizeof(info)) != NEVA_STATUS_OK) {
        neva_println("sshd.service: FAIL process query");
        sys_exit(1);
    }
    NevaProcessGroupCreateV1 group_create = {
        .magic = NEVA_PROCESS_GROUP_CREATE_MAGIC,
        .version = NEVA_JOB_CONTROL_ABI_VERSION,
        .size = sizeof(group_create),
        .leader_process_handle = process,
        .session_id = 0x200000001ULL,
    };
    int64_t group_result = (int64_t)sys_rpc(
        job_control, JOB_CONTROL_RPC_CREATE_GROUP,
        (uint64_t)(uintptr_t)&group_create, sizeof(group_create));
    if (group_result <= 0 || group_result > UINT32_MAX) {
        neva_println("sshd.service: FAIL group creation");
        sys_exit(1);
    }
    uint32_t group = (uint32_t)group_result;
    NevaProcessGroupInfoV1 group_info;
    if ((NevaStatus)(int64_t)sys_rpc(
            group, PROCESS_GROUP_RPC_QUERY,
            (uint64_t)(uintptr_t)&group_info, sizeof(group_info))
            != NEVA_STATUS_OK
        || (NevaStatus)(int64_t)sys_rpc(
               process, PROCESS_RPC_RESUME, 0, 0) != NEVA_STATUS_OK) {
        neva_println("sshd.service: FAIL resume");
        sys_exit(1);
    }

    const NevaStartupInfoV1* startup =
        (const NevaStartupInfoV1*)(uintptr_t)USER_STARTUP_INFO_BASE;
    if ((NevaStatus)sys_service_call(
            control, INITD_CONTROL_READY, startup->unit_id,
            startup->instance_generation, 0, 0,
            NEVA_DEADLINE_INFINITE).status != NEVA_STATUS_OK) {
        neva_println("sshd.service: FAIL control ready");
        sys_exit(1);
    }

    uint32_t exit_event = (uint32_t)exit_result;
    while (sys_event_wait(exit_event, 0, EVENT_WAIT_NONBLOCK)
           == NEVA_STATUS_WOULD_BLOCK) {
        (void)serve_catalog(
            binding, catalog, system, group, job_control, 0, &info, &group_info);
    }
    (void)sys_wait_capability(
        process, WAIT_REPORT_EXITED, NEVA_DEADLINE_INFINITE);
    (void)sys_rpc(domain, SERVICE_DOMAIN_RPC_TERMINATE, 0, 0);
    (void)sys_event_wait(empty_event, NEVA_DEADLINE_INFINITE, 0);
    sys_exit(1);
}

void main(int argc, char* argv[]) {
    if (argc >= 1 && strcmp(argv[0], "sshd") == 0) {
        run_sshd_service();
    }
    uint32_t factory = startup_handle(
        "factory", NEVA_OBJECT_TYPE_PROCESS_FACTORY);
    uint32_t executable = startup_handle("session.exec", NEVA_OBJECT_TYPE_FILE);
    uint32_t console = startup_handle("console", 0);
    uint32_t ready = startup_handle("boot.ready", NEVA_OBJECT_TYPE_EVENT);
    uint32_t system = startup_handle("system", 0);
    uint32_t root = startup_handle(
        "fs.root", NEVA_OBJECT_TYPE_NAMESPACE_VIEW);
    uint32_t auth = startup_handle("auth", NEVA_OBJECT_TYPE_REMOTE_OBJECT);
    uint32_t proof = startup_handle(
        "autologin", NEVA_OBJECT_TYPE_REMOTE_OBJECT);
    uint32_t manager_domain = startup_handle(
        "domain", NEVA_OBJECT_TYPE_SERVICE_DOMAIN);
    uint32_t job_control = startup_handle(
        "job.control", NEVA_OBJECT_TYPE_JOB_CONTROL);
    uint32_t tty_control = startup_handle(
        "tty.control", NEVA_OBJECT_TYPE_TTY_CONTROLLER);
    uint32_t tcpip = startup_handle("tcpip", NEVA_OBJECT_TYPE_REMOTE_OBJECT);
    NevaStartupHandleV1 forbidden;
    NevaDomainLimitsV1 limits = session_limits(0);
    if (!factory || !executable || !console || !system || !root || !auth || !ready
        || !proof || !manager_domain || !job_control || !tty_control
        || neva_startup_find("bundle", &forbidden) != NEVA_STATUS_NOT_FOUND
        || neva_startup_find("credential", &forbidden)
               != NEVA_STATUS_NOT_FOUND
        || sys_factory_create_domain(factory, &limits)
               != NEVA_STATUS_ACCESS_DENIED
        || apply_autologin(auth, proof) < 0 || neva_geteuid() != 1000) {
        neva_println("B8_SESSION_MANAGER: FAIL bootstrap/auth boundary");
        sys_exit(1);
    }

    NevaServiceResult tty_result = sys_service_call(
        tty_control, TTY_CONTROLLER_RPC_OPEN_UART, 0, 0, 0, 0,
        NEVA_DEADLINE_INFINITE);
    if (tty_result.status != NEVA_STATUS_OK || !tty_result.handle) {
        neva_println("C8_SESSION_TTY: FAIL open UART");
        sys_exit(1);
    }
    uint32_t tty = tty_result.handle;
    g_tty_controller = tty_control;
    int recovery = recover_live_session(
        job_control, manager_domain, system, tty);
    if (recovery < 0) {
        neva_println("C7_MANAGER_RESTART: FAIL");
        sys_exit(1);
    }
    // A recovered session already owns its child domain. Do not allocate an
    // unused domain every time its manager is replaced.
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
    NevaServiceResult client_tty = sys_service_call(tty_control, TTY_CONTROLLER_RPC_OPEN_UART,
        NEVA_TTY_OPEN_CLIENT, 0, 0, 0, NEVA_DEADLINE_INFINITE);
    if (client_tty.status != NEVA_STATUS_OK || !client_tty.handle) sys_exit(1);
    uint32_t domain = (uint32_t)domain_result;
    uint32_t port = create_catalog(factory);
    uint32_t binding = port ? bind_catalog(port, manager_domain, 1) : 0;
    uint32_t catalog = port ? mint_catalog(port) : 0;
    int64_t empty_result = domain ? (int64_t)sys_rpc(
        domain, SERVICE_DOMAIN_RPC_DUP_EMPTY_EVENT, 0, 0) : 0;
    uint64_t catalog_interface = NEVA_USER_CATALOG_INTERFACE_BASE
        + neva_geteuid();
    NevaStatus port_registration = port ? (NevaStatus)(int64_t)sys_rpc(
        job_control, JOB_CONTROL_RPC_REGISTER_MANAGER_PORT, port,
        catalog_interface) : NEVA_STATUS_BAD_STATE;
    if (!port || !binding || !catalog
        || port_registration != NEVA_STATUS_OK || empty_result <= 0
        || empty_result > UINT32_MAX) {
        neva_println("B8_SESSION_MANAGER: FAIL catalog/domain setup");
        sys_exit(1);
    }
    uint32_t empty_event = (uint32_t)empty_result;
    int64_t process_result = spawn_shell(
        factory, executable, domain, console, system, root, catalog,
        client_tty.handle, ready, tcpip);
    (void)sys_handle_close(client_tty.handle);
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
        || job_info.last_transition != NEVA_PROCESS_TRANSITION_CREATED
        || job_info.job_control_id != 0 || job_info.session_id != 0
        || job_info.process_group_id != 0
        || job_info.process_group_generation != 0 || job_info.flags != 0
        || info.euid != 1000) {
        neva_println("B8_SESSION_MANAGER: FAIL child identity");
        sys_exit(1);
    }

    NevaProcessGroupCreateV1 group_create = {
        .magic = NEVA_PROCESS_GROUP_CREATE_MAGIC,
        .version = NEVA_JOB_CONTROL_ABI_VERSION,
        .size = sizeof(group_create),
        .leader_process_handle = process,
        .session_id = 0x100000001ULL,
    };
    int64_t group_result = (int64_t)sys_rpc(
        job_control, JOB_CONTROL_RPC_CREATE_GROUP,
        (uint64_t)(uintptr_t)&group_create, sizeof(group_create));
    if (group_result <= 0 || group_result > UINT32_MAX) {
        neva_println("C7_JOB_CONTROL: FAIL group creation");
        sys_exit(1);
    }
    uint32_t group = (uint32_t)group_result;
    g_foreground_group = sys_handle_dup(group,
        HANDLE_RIGHT_RPC | HANDLE_RIGHT_SIGNAL | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_TRANSFER);
    if (!g_foreground_group) sys_exit(1);
    NevaProcessGroupInfoV1 group_info;
    int64_t process_state_event = (int64_t)sys_rpc(
        process, PROCESS_RPC_DUP_STATE_EVENT, 0, 0);
    int64_t group_state_event = (int64_t)sys_rpc(
        group, PROCESS_GROUP_RPC_DUP_STATE_EVENT, 0, 0);
    if (process_state_event <= 0 || process_state_event > UINT32_MAX
        || group_state_event <= 0 || group_state_event > UINT32_MAX
        || (NevaStatus)(int64_t)sys_rpc(
               group, PROCESS_GROUP_RPC_QUERY,
               (uint64_t)(uintptr_t)&group_info, sizeof(group_info))
               != NEVA_STATUS_OK
        || group_info.process_group_id == 0 || group_info.generation == 0
        || group_info.member_count != 1
        || group_info.leader_process_id != info.process_id
        || neva_tty_set_foreground(tty, group) != NEVA_STATUS_OK
        || (NevaStatus)(int64_t)sys_rpc(
               process, PROCESS_RPC_RESUME, 0, 0) != NEVA_STATUS_OK
        || (NevaStatus)(int64_t)sys_rpc(
               process, PROCESS_RPC_QUERY_JOB_CONTROL,
               (uint64_t)(uintptr_t)&job_info, sizeof(job_info))
               != NEVA_STATUS_OK
        || job_info.last_transition != NEVA_PROCESS_TRANSITION_RUNNING
        || job_info.job_control_id == 0
        || job_info.session_id != group_info.session_id
        || job_info.process_group_id != group_info.process_group_id
        || job_info.process_group_generation != group_info.generation
        || (job_info.flags & (NEVA_PROCESS_JOB_FLAG_ATTACHED
                              | NEVA_PROCESS_JOB_FLAG_GROUP_LEADER
                              | NEVA_PROCESS_JOB_FLAG_SESSION_LEADER))
               != (NEVA_PROCESS_JOB_FLAG_ATTACHED
                   | NEVA_PROCESS_JOB_FLAG_GROUP_LEADER
                   | NEVA_PROCESS_JOB_FLAG_SESSION_LEADER)) {
        neva_println("C7_JOB_CONTROL: FAIL attach/resume");
        sys_exit(1);
    }

    if ((NevaStatus)(int64_t)sys_rpc(
            group, PROCESS_GROUP_RPC_SIGNAL, SIGSTOP,
            group_info.generation) != NEVA_STATUS_OK) {
        neva_println("C7_JOB_CONTROL: FAIL stop");
        sys_exit(1);
    }
    NevaWaitResult stopped = sys_wait_capability(
        process, WAIT_REPORT_STOPPED | WAIT_NOHANG, NEVA_DEADLINE_INFINITE);
    if (stopped.status != NEVA_STATUS_OK || stopped.kind != WAIT_KIND_STOPPED
        || stopped.child_pid != info.process_id || stopped.exit_status != SIGSTOP
        || (NevaStatus)(int64_t)sys_rpc(
               process, PROCESS_RPC_QUERY_JOB_CONTROL,
               (uint64_t)(uintptr_t)&job_info, sizeof(job_info))
               != NEVA_STATUS_OK
        || job_info.state != NEVA_PROCESS_STOPPED
        || job_info.last_transition != NEVA_PROCESS_TRANSITION_STOPPED
        || (NevaStatus)(int64_t)sys_event_wait(
               (uint32_t)process_state_event, 0, EVENT_WAIT_NONBLOCK)
               != NEVA_STATUS_OK) {
        neva_println("C7_JOB_CONTROL: FAIL stopped report");
        sys_exit(1);
    }
    if ((NevaStatus)(int64_t)sys_rpc(
            group, PROCESS_GROUP_RPC_SIGNAL, SIGCONT,
            group_info.generation) != NEVA_STATUS_OK) {
        neva_println("C7_JOB_CONTROL: FAIL continue");
        sys_exit(1);
    }
    NevaWaitResult continued = sys_wait_capability(
        group, WAIT_REPORT_CONTINUED | WAIT_NOHANG,
        NEVA_DEADLINE_INFINITE);
    if (continued.status != NEVA_STATUS_OK
        || continued.kind != WAIT_KIND_CONTINUED
        || continued.child_pid != info.process_id
        || continued.exit_status != SIGCONT) {
        NevaStatus query_status = (NevaStatus)(int64_t)sys_rpc(
            process, PROCESS_RPC_QUERY_JOB_CONTROL,
            (uint64_t)(uintptr_t)&job_info, sizeof(job_info));
        if (continued.status == NEVA_STATUS_WOULD_BLOCK
            && query_status == NEVA_STATUS_OK
            && job_info.last_transition
                   == NEVA_PROCESS_TRANSITION_CONTINUED) {
            neva_println("C7_JOB_CONTROL: FAIL continued report missing");
        } else {
            neva_println("C7_JOB_CONTROL: FAIL continued transition");
        }
        sys_exit(1);
    }
    if ((NevaStatus)(int64_t)sys_event_wait(
            (uint32_t)process_state_event, 0, EVENT_WAIT_NONBLOCK)
            != NEVA_STATUS_OK) {
        neva_println("C7_JOB_CONTROL: FAIL continued process event");
        sys_exit(1);
    }
    if ((NevaStatus)(int64_t)sys_event_wait(
            (uint32_t)group_state_event, 0, EVENT_WAIT_NONBLOCK)
            != NEVA_STATUS_OK) {
        neva_println("C7_JOB_CONTROL: FAIL continued group event");
        sys_exit(1);
    }

    uint32_t signal_only = sys_handle_dup(
        group, HANDLE_RIGHT_RPC | HANDLE_RIGHT_SIGNAL);
    NevaProcessGroupInfoV1 denied_info;
    if (!signal_only
        || (NevaStatus)(int64_t)sys_rpc(
               signal_only, PROCESS_GROUP_RPC_QUERY,
               (uint64_t)(uintptr_t)&denied_info, sizeof(denied_info))
               == NEVA_STATUS_OK
        || (NevaStatus)(int64_t)sys_rpc(
               group, PROCESS_GROUP_RPC_SIGNAL, SIGSTOP,
               group_info.generation + 1U) != NEVA_STATUS_STALE) {
        neva_println("C7_JOB_CONTROL: FAIL rights/stale generation");
        sys_exit(1);
    }
    for (uint32_t cycle = 0; cycle < NEVA_PROCESS_REPORT_MAX / 2U; cycle++) {
        uint32_t stop_handle = cycle == 0 ? signal_only : group;
        if ((NevaStatus)(int64_t)sys_rpc(
                stop_handle, PROCESS_GROUP_RPC_SIGNAL, SIGSTOP,
                group_info.generation) != NEVA_STATUS_OK
            || (NevaStatus)(int64_t)sys_rpc(
                   group, PROCESS_GROUP_RPC_SIGNAL, SIGCONT,
                   group_info.generation) != NEVA_STATUS_OK) {
            neva_println("C7_JOB_CONTROL: FAIL report fill");
            sys_exit(1);
        }
    }
    if ((NevaStatus)(int64_t)sys_rpc(
            group, PROCESS_GROUP_RPC_SIGNAL, SIGSTOP,
            group_info.generation) != NEVA_STATUS_LIMIT_REACHED
        || (NevaStatus)(int64_t)sys_rpc(
               process, PROCESS_RPC_QUERY_JOB_CONTROL,
               (uint64_t)(uintptr_t)&job_info, sizeof(job_info))
               != NEVA_STATUS_OK
        || job_info.state != NEVA_PROCESS_RUNNING
        || job_info.last_transition != NEVA_PROCESS_TRANSITION_CONTINUED) {
        neva_println("C7_JOB_CONTROL: FAIL report backpressure");
        sys_exit(1);
    }
    for (uint32_t report = 0; report < NEVA_PROCESS_REPORT_MAX; report++) {
        uint32_t expected_kind = (report & 1U) == 0
            ? WAIT_KIND_STOPPED : WAIT_KIND_CONTINUED;
        NevaWaitResult queued = sys_wait_capability(
            process, WAIT_REPORT_STOPPED | WAIT_REPORT_CONTINUED | WAIT_NOHANG,
            NEVA_DEADLINE_INFINITE);
        if (queued.status != NEVA_STATUS_OK || queued.kind != expected_kind) {
            neva_println("C7_JOB_CONTROL: FAIL report FIFO");
            sys_exit(1);
        }
    }
    if (sys_wait_capability(
            (1U << 31) | group_info.generation,
            WAIT_REPORT_STOPPED | WAIT_NOHANG,
            NEVA_DEADLINE_INFINITE).status != NEVA_STATUS_BAD_HANDLE) {
        neva_println("C7_JOB_CONTROL: FAIL forged selector");
        sys_exit(1);
    }
    (void)sys_handle_close(signal_only);

    NevaJobControlEnumerateEntryV1 entries[4];
    NevaJobControlEnumerateV1 enumeration = {
        .magic = NEVA_JOB_CONTROL_ENUMERATE_MAGIC,
        .version = NEVA_JOB_CONTROL_ABI_VERSION,
        .size = sizeof(enumeration),
        .entries_address = (uint64_t)(uintptr_t)entries,
        .capacity = 4,
    };
    if ((NevaStatus)(int64_t)sys_rpc(
            job_control, JOB_CONTROL_RPC_ENUMERATE,
            (uint64_t)(uintptr_t)&enumeration, sizeof(enumeration))
            != NEVA_STATUS_OK
        || enumeration.count != 1
        || entries[0].process_id != info.process_id
        || entries[0].process_group_id != group_info.process_group_id
        || !entries[0].process_handle || !entries[0].group_handle) {
        neva_println("C7_JOB_CONTROL: FAIL recovery enumeration");
        sys_exit(1);
    }
    (void)sys_handle_close(entries[0].process_handle);
    (void)sys_handle_close(entries[0].group_handle);
    uint32_t exit_event = (uint32_t)exit_result;
    neva_println("B8_FACTORY_SCOPE: non-root/owned-domain limits PASS");
    neva_println("B8_SESSION_READY: uid-scoped manager/catalog PASS");
    neva_println("C7_PROCESS_CAPABILITY: generation/sequence query PASS");
    neva_println("C7_JOB_CONTROL: group/FIFO/rights/recovery PASS");
    neva_println("C8_UART_SESSION: foreground terminal capability PASS");

    uint32_t tty_state_event = duplicate_tty_state_event(tty);
    if (!tty_state_event) {
        neva_println("C8_SESSION_TTY: FAIL state event");
        sys_exit(1);
    }
    int restart_manager = 0;
    while (!restart_manager
           && sys_event_wait(exit_event, 0, EVENT_WAIT_NONBLOCK)
                  == NEVA_STATUS_WOULD_BLOCK) {
        if (restore_tty_after_restart(
                tty, &tty_state_event) < 0) {
            neva_println("C8_SESSION_TTY: FAIL restart recovery");
            sys_exit(1);
        }
        restart_manager = serve_catalog(
            binding, catalog, system, group, job_control, tty, &info, &group_info);
    }
    if (restart_manager) sys_exit(77);
    (void)sys_handle_close(tty_state_event);

    NevaWaitResult exited = sys_wait_capability(
        process, WAIT_REPORT_EXITED, NEVA_DEADLINE_INFINITE);
    if (exited.status != NEVA_STATUS_OK || exited.kind != WAIT_KIND_EXITED
        || exited.child_pid != info.process_id) {
        neva_println("C7_JOB_CONTROL: FAIL exit wait");
        sys_exit(1);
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
