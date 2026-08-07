//
// test_user_access — Adversarial tests for kernel-to-userspace copies.
//

#include "libneva.h"

static const uint64_t g_read_only_output[4] = { 0, 0, 0, 0 };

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

    if (failed == 0) {
        neva_println("USER_ACCESS_TEST: PASS");
    }
    sys_exit(failed == 0 ? 0 : 1);
}
