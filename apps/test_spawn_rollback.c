//
// test_spawn_rollback — Verify failed process publication releases resources.
//

#include "libneva.h"

#define MAX_CHILDREN 40
#define FAILURE_ATTEMPTS 8
#define STABLE_ROUNDS 4
#define STABLE_LIMIT 128
#define YIELDS_PER_ROUND 64

static int read_memory_info(uint64_t info[4]) {
    return sys_rpc(3, SYSTEM_RPC_MEM_INFO, (uint64_t)(uintptr_t)info,
                   4 * sizeof(uint64_t)) == 4 ? 0 : -1;
}

static void fail(const char* reason) {
    neva_print("SPAWN_ROLLBACK_TEST: FAIL (");
    neva_print(reason);
    neva_println(")");
    sys_exit(1);
}

static int read_stable_memory_info(uint64_t stable[4]) {
    uint64_t previous[4];
    uint64_t current[4];
    if (read_memory_info(previous) < 0) return -1;

    int stable_rounds = 0;
    for (int round = 0; round < STABLE_LIMIT; round++) {
        for (int i = 0; i < YIELDS_PER_ROUND; i++) sys_yield();
        if (read_memory_info(current) < 0) return -1;
        if (current[0] == previous[0] && current[2] == previous[2]) {
            stable_rounds++;
        } else {
            stable_rounds = 0;
        }
        for (int i = 0; i < 4; i++) previous[i] = current[i];
        if (stable_rounds == STABLE_ROUNDS) {
            for (int i = 0; i < 4; i++) stable[i] = current[i];
            return 0;
        }
    }
    return -1;
}

void main(void) {
    uint32_t children[MAX_CHILDREN];
    int child_count = 0;
    uint64_t invalid_before[4];
    uint64_t invalid_after[4];
    const char too_many_args[] =
        "true 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16";

    if (read_memory_info(invalid_before) < 0
        || sys_spawn_argv("true", too_many_args,
                          sizeof(too_many_args) - 1) != (uint64_t)-1
        || read_memory_info(invalid_after) < 0
        || invalid_before[0] != invalid_after[0]
        || invalid_before[2] != invalid_after[2]) {
        fail("oversized argv rollback");
    }

    // Keep exited children as unreaped zombies until the scheduler table is
    // full. This deterministically exercises publication failure on one CPU.
    for (int i = 0; i < MAX_CHILDREN; i++) {
        uint64_t pid = sys_spawn_argv("true", "true", 4);
        if (pid == (uint64_t)-1) break;
        children[child_count++] = (uint32_t)pid;
        sys_yield();
    }
    if (child_count == 0 || child_count == MAX_CHILDREN) {
        fail("scheduler did not reject spawn");
    }

    uint64_t before[4];
    uint64_t after[4];
    if (read_stable_memory_info(before) < 0) fail("meminfo before");

    for (int i = 0; i < FAILURE_ATTEMPTS; i++) {
        if (sys_spawn_argv("true", "true", 4) != (uint64_t)-1) {
            fail("spawn unexpectedly succeeded");
        }
    }

    if (read_memory_info(after) < 0) fail("meminfo after");
    if (before[0] != after[0] || before[2] != after[2]) {
        fail("failed spawn leaked resources");
    }

    for (int i = 0; i < child_count; i++) {
        if (sys_wait(children[i]) < 0) fail("zombie reap");
    }

    neva_println("SPAWN_ROLLBACK_TEST: PASS");
    sys_exit(0);
}
