//
// test_sleep — Verifies SYS_SLEEP blocks and wakes correctly
//

#include "libneva.h"

void main(void) {
    neva_println("SLEEP_TEST: sleeping 500ms...");
    uint64_t start = sys_rpc(3, SYSTEM_RPC_UPTIME, 0, 0);
    sys_sleep(500);
    uint64_t end = sys_rpc(3, SYSTEM_RPC_UPTIME, 0, 0);
    uint64_t elapsed = end - start;
    if (end >= start && elapsed >= 450 && elapsed <= 1500) {
        neva_println("SLEEP_TEST: PASS (monotonic 500ms deadline)");
        sys_exit(0);
    }
    neva_println("SLEEP_TEST: FAIL (invalid uptime/deadline)");
    sys_exit(1);
}
