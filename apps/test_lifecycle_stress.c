//
// Exercise exit, remote SIGKILL, fault, wait, orphan reaping, and ASID reuse.
//

#include "libneva.h"

#define EXIT_ITERATIONS   64
#define KILL_ITERATIONS   64
#define FAULT_ITERATIONS  16
#define ORPHAN_ITERATIONS 64
#define QUIESCE_ROUNDS    128
#define YIELDS_PER_ROUND  64
#define BASELINE_STABLE_ROUNDS 4

static int read_memory_info(uint64_t info[4]) {
    return sys_rpc(3, SYSTEM_RPC_MEM_INFO, (uint64_t)(uintptr_t)info,
                   4 * sizeof(uint64_t)) == 4 ? 0 : -1;
}

static int exercise_exit(void) {
    int64_t child = sys_fork();
    if (child == 0) sys_exit(23);
    return child > 0 && sys_wait((uint32_t)child) == 23 ? 0 : -1;
}

static int exercise_remote_kill(void) {
    int64_t child = sys_fork();
    if (child == 0) {
        for (;;) sys_yield();
    }
    if (child < 0) return -1;
    for (int i = 0; i < 4; i++) sys_yield();
    if (sys_kill((uint32_t)child, SIGKILL) != 0) return -1;
    return sys_wait((uint32_t)child) == 128 + SIGKILL ? 0 : -1;
}

static int exercise_fault(void) {
    int64_t child = sys_fork();
    if (child == 0) {
        volatile uint32_t* invalid = (volatile uint32_t*)0;
        *invalid = 1;
        sys_exit(99);
    }
    return child > 0 && sys_wait((uint32_t)child) == 128 + SIGSEGV ? 0 : -1;
}

static int exercise_orphan(void) {
    int64_t child = sys_fork();
    if (child == 0) {
        int64_t grandchild = sys_fork();
        if (grandchild == 0) {
            for (int i = 0; i < 8; i++) sys_yield();
            sys_exit(0);
        }
        sys_exit(grandchild > 0 ? 0 : 1);
    }
    return child > 0 && sys_wait((uint32_t)child) == 0 ? 0 : -1;
}

static int warmup(void) {
    if (exercise_exit() < 0 || exercise_remote_kill() < 0
        || exercise_fault() < 0 || exercise_orphan() < 0) {
        return -1;
    }
    return 0;
}

static int read_stable_memory_info(uint64_t stable[4]) {
    uint64_t previous[4] = { 0, 0, 0, 0 };
    uint64_t current[4] = { 0, 0, 0, 0 };
    if (read_memory_info(previous) < 0) return -1;

    int stable_rounds = 0;
    for (int round = 0; round < QUIESCE_ROUNDS; round++) {
        for (int i = 0; i < YIELDS_PER_ROUND; i++) sys_yield();
        if (read_memory_info(current) < 0) return -1;
        if (current[0] == previous[0] && current[2] == previous[2]) {
            stable_rounds++;
        } else {
            stable_rounds = 0;
        }
        for (int i = 0; i < 4; i++) previous[i] = current[i];
        if (stable_rounds == BASELINE_STABLE_ROUNDS) {
            for (int i = 0; i < 4; i++) stable[i] = current[i];
            return 0;
        }
    }
    return -1;
}

void main(void) {
    uint64_t before[4] = { 0, 0, 0, 0 };
    uint64_t after[4] = { 0, 0, 0, 0 };

    if (warmup() < 0 || read_stable_memory_info(before) < 0) {
        neva_println("LIFECYCLE_STRESS_TEST: FAIL warmup");
        sys_exit(1);
    }

    neva_println("LIFECYCLE_STRESS_TEST: exit/wait phase");
    for (int i = 0; i < EXIT_ITERATIONS; i++) {
        if (exercise_exit() < 0) {
            neva_println("LIFECYCLE_STRESS_TEST: FAIL exit/wait");
            sys_exit(1);
        }
    }
    neva_println("LIFECYCLE_STRESS_TEST: remote-kill phase");
    for (int i = 0; i < KILL_ITERATIONS; i++) {
        if (exercise_remote_kill() < 0) {
            neva_println("LIFECYCLE_STRESS_TEST: FAIL remote kill");
            sys_exit(1);
        }
    }
    neva_println("LIFECYCLE_STRESS_TEST: fault phase");
    for (int i = 0; i < FAULT_ITERATIONS; i++) {
        if (exercise_fault() < 0) {
            neva_println("LIFECYCLE_STRESS_TEST: FAIL fault");
            sys_exit(1);
        }
    }
    neva_println("LIFECYCLE_STRESS_TEST: orphan phase");
    for (int i = 0; i < ORPHAN_ITERATIONS; i++) {
        if (exercise_orphan() < 0) {
            neva_println("LIFECYCLE_STRESS_TEST: FAIL orphan");
            sys_exit(1);
        }
    }

    // Orphans have no waiter, so allow their independently scheduled children
    // to exit and require bounded convergence back to the exact baseline.
    // More than 256 address spaces were created above, which also exercises
    // generation-safe ASID rollover.
    int quiesced = 0;
    for (int round = 0; round < QUIESCE_ROUNDS; round++) {
        for (int i = 0; i < YIELDS_PER_ROUND; i++) sys_yield();
        if (read_memory_info(after) == 0 && after[0] == before[0]
            && after[2] == before[2]) {
            quiesced = 1;
            break;
        }
    }

    if (!quiesced) {
        neva_print("LIFECYCLE_STRESS_TEST: counts ");
        neva_print_int(before[0]);
        neva_print("/");
        neva_print_int(after[0]);
        neva_print(" ");
        neva_print_int(before[2]);
        neva_print("/");
        neva_print_int(after[2]);
        neva_print("\n");
        neva_println("LIFECYCLE_STRESS_TEST: FAIL accounting");
        sys_exit(1);
    }

    neva_println("LIFECYCLE_STRESS_TEST: PASS");
    sys_exit(0);
}
