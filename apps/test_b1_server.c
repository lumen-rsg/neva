#include "libneva.h"

static uint32_t named(const char* name, uint32_t type) {
    NevaStartupHandleV1 record;
    if (neva_startup_find(name, &record) != NEVA_STATUS_OK
        || record.object_type != type) {
        return NEVA_INVALID_HANDLE;
    }
    return record.handle;
}

void main(void) {
    uint32_t port = named("port", NEVA_OBJECT_TYPE_SERVICE_PORT);
    uint32_t domain = named("domain", NEVA_OBJECT_TYPE_SERVICE_DOMAIN);
    uint32_t process = named("process", NEVA_OBJECT_TYPE_PROCESS);
    const NevaStartupInfoV1* startup =
        (const NevaStartupInfoV1*)(uintptr_t)USER_STARTUP_INFO_BASE;
    if (!port || !domain || !process) {
        neva_println("B1_SERVER: FAIL bootstrap");
        sys_exit(1);
    }
    NevaStartupHandleV1 missing;
    if (neva_startup_find("missing", &missing) != NEVA_STATUS_NOT_FOUND) {
        neva_println("B1_SERVER: FAIL missing binding");
        sys_exit(1);
    }
    int64_t binding_result = NEVA_STATUS_BUSY;
    while (binding_result == NEVA_STATUS_BUSY
           || binding_result == NEVA_STATUS_STALE) {
        NevaServicePortInfoV1 info;
        if ((NevaStatus)(int64_t)sys_rpc(
                port, SERVICE_PORT_RPC_QUERY, (uint64_t)(uintptr_t)&info,
                sizeof(info)) != NEVA_STATUS_OK) {
            neva_println("B1_SERVER: FAIL query");
            sys_exit(1);
        }
        NevaServicePortBindV1 bind = {
            .magic = NEVA_SERVICE_BIND_MAGIC,
            .version = NEVA_SERVICE_ABI_VERSION,
            .size = sizeof(bind),
            .expected_generation = info.generation,
            .domain_handle = domain,
        };
        binding_result = (int64_t)sys_rpc(
            port, SERVICE_PORT_RPC_BIND, (uint64_t)(uintptr_t)&bind,
            sizeof(bind));
        if (binding_result == NEVA_STATUS_BUSY
            || binding_result == NEVA_STATUS_STALE) {
            sys_yield();
        }
    }
    if (binding_result <= 0 || binding_result > UINT32_MAX) {
        neva_println("B1_SERVER: FAIL bind");
        sys_exit(1);
    }
    uint32_t binding = (uint32_t)binding_result;
    if (startup->unit_id == 0xB105U) {
        if ((int64_t)sys_rpc(process, PROCESS_RPC_DUP_EXIT_EVENT, 0, 0)
                != NEVA_STATUS_NO_MEMORY) {
            neva_println("B1_SERVER: FAIL handle quota");
            sys_exit(1);
        }
        neva_println("B1_SERVER: HANDLE QUOTA PASS");
        sys_exit(0);
    }
    uint32_t replies = startup->unit_id == 0xB104U ? 4U : 1U;
    uint32_t reply_index = 0;
    while (reply_index < replies) {
        NevaServiceInvocation invocation = sys_service_recv(
            binding, NEVA_DEADLINE_INFINITE);
        if (invocation.status == NEVA_STATUS_WOULD_BLOCK) {
            sys_yield();
            continue;
        }
        if (invocation.status != NEVA_STATUS_OK || invocation.method != 1) {
            neva_print("B1_SERVER: FAIL receive status=");
            neva_print_int((uint64_t)(int64_t)invocation.status);
            neva_print(" method=");
            neva_print_int(invocation.method);
            neva_putc('\n');
            sys_exit(1);
        }
        if (startup->unit_id == 0xB102U) {
            neva_println("B1_SERVER: CRASH");
            sys_exit(77);
        }
        if (startup->unit_id == 0xB106U
            && (invocation.handle == NEVA_INVALID_HANDLE
                || invocation.second_handle == NEVA_INVALID_HANDLE
                || invocation.handle == invocation.second_handle
                || sys_event_signal(invocation.handle, 1) != NEVA_STATUS_OK
                || sys_event_signal(invocation.second_handle, 1)
                       != NEVA_STATUS_OK)) {
            neva_println("B1_SERVER: FAIL paired transfer");
            sys_exit(1);
        }
        if (sys_service_reply(binding, invocation.invocation,
                              invocation.arg0 + invocation.arg1, 0)
            != NEVA_STATUS_OK) {
            neva_println("B1_SERVER: FAIL reply");
            sys_exit(1);
        }
        if (reply_index == 0 && startup->unit_id == 0xB104U
            && sys_service_reply(binding, invocation.invocation, 0, 0)
                   != NEVA_STATUS_STALE) {
            neva_println("B1_SERVER: FAIL stale reply");
            sys_exit(1);
        }
        neva_println("B1_SERVER: REPLY");
        if (startup->unit_id == 0xB106U) {
            neva_println("B1_SERVER: PAIRED TRANSFER PASS");
        }
        reply_index++;
    }
    if (startup->unit_id == 0xB104U) neva_println("B1_SERVER: STALE PASS");
    sys_exit(0);
}
