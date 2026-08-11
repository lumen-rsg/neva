#include "libneva.h"

static void fail(const char* reason) {
    neva_print("B3_CATALOG_TEST: FAIL ");
    neva_println(reason);
    sys_exit(1);
}

void main(void) {
    uint32_t catalog = sys_ns_lookup("named");
    if (!catalog || sys_ns_lookup("console") != 0
        || sys_ns_lookup("vfs") != 0) {
        fail("kernel bootstrap boundary");
    }

    uint32_t console = neva_catalog_lookup("console");
    uint32_t vfs = neva_catalog_lookup("vfs");
    if (!console || !vfs || neva_catalog_lookup("admin") != 0
        || neva_catalog_lookup("unknown.service") != 0
        || sys_ns_register("user.b3", console, HANDLE_RIGHT_ALL) != -1) {
        fail("bounded public view");
    }

    NevaServiceResult count = sys_service_call(
        catalog, NAMED_RPC_COUNT, 0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
    if (count.status != NEVA_STATUS_ACCESS_DENIED) {
        fail("public enumeration");
    }

    uint32_t attenuated = sys_handle_dup(
        console, HANDLE_RIGHT_ADMIN | HANDLE_RIGHT_TRANSFER);
    if (!attenuated
        || sys_rpc(attenuated, CONSOLE_RPC_PRINT,
                   (uint64_t)(uintptr_t)"amplified\n", 0) != (uint64_t)-1) {
        fail("rights amplification");
    }

    static const char* services[] = { "auth", "compositor", "tcpip" };
    for (uint32_t index = 0; index < 3; index++) {
        uint32_t endpoint = neva_service_resolve(services[index]);
        if (!endpoint) fail("activation resolve");
        (void)sys_handle_close(endpoint);
    }

    (void)sys_handle_close(attenuated);
    (void)sys_handle_close(vfs);
    (void)sys_handle_close(console);
    (void)sys_handle_close(catalog);
    neva_println("B3_CATALOG_TEST: PASS");
    sys_exit(0);
}
