//
// test_user_access — Adversarial tests for the EL0 memory boundary.
//

#include "libneva.h"

static const uint64_t g_read_only_output[4] = { 0, 0, 0, 0 };
static const char g_unterminated_name[64] = {
    'x', 'x', 'x', 'x', 'x', 'x', 'x', 'x',
    'x', 'x', 'x', 'x', 'x', 'x', 'x', 'x',
    'x', 'x', 'x', 'x', 'x', 'x', 'x', 'x',
    'x', 'x', 'x', 'x', 'x', 'x', 'x', 'x',
    'x', 'x', 'x', 'x', 'x', 'x', 'x', 'x',
    'x', 'x', 'x', 'x', 'x', 'x', 'x', 'x',
    'x', 'x', 'x', 'x', 'x', 'x', 'x', 'x',
    'x', 'x', 'x', 'x', 'x', 'x', 'x', 'x',
};

void main(void) {
    int failed = 0;
    uint64_t info[4] = { 0, 0, 0, 0 };

    uint64_t result = sys_rpc(3, SYSTEM_RPC_MEM_INFO, (uint64_t)info, sizeof(info));
    if (result != 4 || info[1] == 0 || info[3] == 0) {
        neva_println("USER_ACCESS_TEST: FAIL valid output");
        failed++;
    }

    result = sys_rpc(3, SYSTEM_RPC_MEM_INFO, 0x40000000ULL, sizeof(info));
    if (result != (uint64_t)-1) {
        neva_println("USER_ACCESS_TEST: FAIL kernel address accepted");
        failed++;
    }

    result = sys_rpc(3, SYSTEM_RPC_MEM_INFO, 0x30000000ULL, sizeof(info));
    if (result != (uint64_t)-1) {
        neva_println("USER_ACCESS_TEST: FAIL unmapped address accepted");
        failed++;
    }

    result = sys_rpc(3, SYSTEM_RPC_MEM_INFO,
                     (uint64_t)(uintptr_t)g_read_only_output, sizeof(g_read_only_output));
    if (result != (uint64_t)-1) {
        neva_println("USER_ACCESS_TEST: FAIL read-only address accepted");
        failed++;
    }

    const char* unmapped = (const char*)0x30000000ULL;
    const char* kernel = (const char*)0x40000000ULL;

    if (sys_spawn(unmapped) != (uint64_t)-1
        || sys_spawn(kernel) != (uint64_t)-1
        || sys_spawn(g_unterminated_name) != (uint64_t)-1
        || sys_spawn_argv("sysinfo", unmapped, 1) != (uint64_t)-1) {
        neva_println("USER_ACCESS_TEST: FAIL SPAWN input accepted");
        failed++;
    }

    if (sys_exec(unmapped, NULL, 0) != -1
        || sys_exec("ps", unmapped, 1) != -1) {
        neva_println("USER_ACCESS_TEST: FAIL EXEC input accepted");
        failed++;
    }

    if (sys_ns_lookup(unmapped) != 0
        || sys_ns_lookup(kernel) != 0
        || sys_ns_lookup(g_unterminated_name) != 0) {
        neva_println("USER_ACCESS_TEST: FAIL NS_LOOKUP input accepted");
        failed++;
    }

    uint32_t console = sys_ns_lookup("console");
    if (console == 0 || sys_ns_register(unmapped, console, 0) != -1) {
        neva_println("USER_ACCESS_TEST: FAIL NS_REGISTER input accepted");
        failed++;
    }

    char unterminated_console[512];
    for (size_t i = 0; i < sizeof(unterminated_console); i++) {
        unterminated_console[i] = 'x';
    }
    if (console == 0
        || sys_rpc(console, CONSOLE_RPC_PRINT, (uint64_t)unmapped, 0) != (uint64_t)-1
        || sys_rpc(console, CONSOLE_RPC_PRINT, (uint64_t)kernel, 0) != (uint64_t)-1
        || sys_rpc(console, CONSOLE_RPC_PRINT,
                   (uint64_t)unterminated_console, 0) != (uint64_t)-1) {
        neva_println("USER_ACCESS_TEST: FAIL console string boundary");
        failed++;
    }

    if (console != 0
        && (sys_spawn_with_console(unmapped, console, NULL, 0) != (uint64_t)-1
            || sys_spawn_with_console("shell", console, unmapped, 1) != (uint64_t)-1)) {
        neva_println("USER_ACCESS_TEST: FAIL SPAWN_WITH_CONSOLE input accepted");
        failed++;
    }

    uint32_t net = sys_ns_lookup("net0");
    if (net != 0) {
        uint8_t mac[6];
        if (sys_rpc(net, NET_RPC_GET_MAC, (uint64_t)mac, 0) != 0
            || sys_rpc(net, NET_RPC_GET_MAC, (uint64_t)unmapped, 0) != (uint64_t)-1
            || sys_rpc(net, NET_RPC_GET_MAC,
                       (uint64_t)g_read_only_output, 0) != (uint64_t)-1
            || sys_rpc(net, NET_RPC_SEND, (uint64_t)unmapped, 64) != (uint64_t)-1
            || sys_rpc(net, NET_RPC_RECV, (uint64_t)unmapped, 64) != (uint64_t)-1) {
            neva_println("USER_ACCESS_TEST: FAIL network buffer boundary");
            failed++;
        }
    }

    uint32_t input = sys_ns_lookup("input0");
    if (input != 0) {
        NevaInputEvent event;
        if (sys_rpc(input, INPUT_RPC_GET_RAW, (uint64_t)&event, 1) == (uint64_t)-1
            || sys_rpc(input, INPUT_RPC_GET_RAW,
                       (uint64_t)unmapped, 1) != (uint64_t)-1
            || sys_rpc(input, INPUT_RPC_GET_RAW,
                       (uint64_t)g_read_only_output, 1) != (uint64_t)-1) {
            neva_println("USER_ACCESS_TEST: FAIL input buffer boundary");
            failed++;
        }
    }

    uint16_t original_groups[16];
    int original_group_count = neva_getgroups(original_groups, 16);
    if (neva_geteuid() == 0 && original_group_count >= 0) {
        const uint16_t test_groups[2] = { 7, 8 };
        uint16_t copied_groups[16] = { 0 };
        int group_failed = 0;
        if (neva_setgroups(test_groups, 2) != 0
            || neva_getgroups(copied_groups, 16) != 2
            || copied_groups[0] != 7 || copied_groups[1] != 8
            || neva_getgroups((uint16_t*)unmapped, 2) != -1
            || neva_setgroups((const uint16_t*)unmapped, 2) != -1
            || neva_getgroups(copied_groups, 16) != 2
            || copied_groups[0] != 7 || copied_groups[1] != 8) {
            group_failed = 1;
        }
        if (neva_setgroups(original_groups, original_group_count) != 0) {
            group_failed = 1;
        }
        if (group_failed) {
            neva_println("USER_ACCESS_TEST: FAIL supplementary group boundary");
            failed++;
        }
    }

    if (failed == 0) {
        neva_println("USER_ACCESS_TEST: PASS");
    }
    sys_exit(failed == 0 ? 0 : 1);
}
