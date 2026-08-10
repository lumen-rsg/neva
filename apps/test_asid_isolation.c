//
// Reuse one virtual address across enough fork lifetimes to roll the ASID epoch.
// Parent and child continuously verify that their private physical pages never
// observe the peer's pattern while the scheduler migrates them across CPUs.
//

#include "libneva.h"

#define ASID_ITERATIONS 272
#define YIELDS_PER_ITERATION 8
#define QUIESCE_ROUNDS 128
#define QUIESCE_YIELDS 32
#define CHILD_MIGRATED (1U << 8)
#define CHILD_CPU_MASK (CHILD_MIGRATED - 1U)

static int read_memory_info(uint64_t info[4]) {
    return sys_rpc(3, SYSTEM_RPC_MEM_INFO, (uint64_t)(uintptr_t)info,
                   4 * sizeof(uint64_t)) == 4 ? 0 : -1;
}

static uint32_t observe_cpu(uint32_t mask) {
    uint64_t cpu = sys_rpc(3, SYSTEM_RPC_GET_CPU_ID, 0, 0);
    return cpu < 32 ? mask | (1U << cpu) : mask;
}

static int wait_for_baseline(const uint64_t baseline[4]) {
    uint64_t current[4] = { 0, 0, 0, 0 };
    for (int round = 0; round < QUIESCE_ROUNDS; round++) {
        for (int i = 0; i < QUIESCE_YIELDS; i++) sys_yield();
        if (read_memory_info(current) == 0
            && current[0] == baseline[0]
            && current[2] == baseline[2]) {
            return 0;
        }
    }
    return -1;
}

void main(void) {
    int64_t warmup = sys_fork();
    if (warmup == 0) sys_exit(0);
    if (warmup < 0 || sys_wait((uint32_t)warmup) != 0) {
        neva_println("ASID_ISOLATION_TEST: FAIL warmup");
        sys_exit(1);
    }

    volatile uint64_t* page = (volatile uint64_t*)sys_sbrk(USER_PAGE_SIZE);
    if (page == (volatile uint64_t*)UINTPTR_MAX) {
        neva_println("ASID_ISOLATION_TEST: FAIL sbrk");
        sys_exit(1);
    }
    // C2 sbrk reserves lazily. Materialize the test page before recording the
    // physical-page baseline used by the ASID rollover loop.
    *page = 0;

    uint64_t baseline[4] = { 0, 0, 0, 0 };
    if (read_memory_info(baseline) < 0) {
        neva_println("ASID_ISOLATION_TEST: FAIL baseline");
        sys_exit(1);
    }

    uint32_t cpu_mask = observe_cpu(0);
    int migration_observed = 0;
    for (uint64_t iteration = 0; iteration < ASID_ITERATIONS; iteration++) {
        uint64_t parent_value = 0x13579BDF2468ACE0ULL ^ iteration;
        uint64_t child_value = ~parent_value;
        *page = parent_value;

        int64_t child = sys_fork();
        if (child == 0) {
            uint32_t child_cpu_mask = observe_cpu(0);
            *page = child_value;
            for (int round = 0; round < YIELDS_PER_ITERATION; round++) {
                sys_yield();
                child_cpu_mask = observe_cpu(child_cpu_mask);
                if (*page != child_value) sys_exit(0);
            }
            uint32_t status = child_cpu_mask == 0 ? 1 : child_cpu_mask;
            if ((child_cpu_mask & (child_cpu_mask - 1U)) != 0) {
                status |= CHILD_MIGRATED;
            }
            sys_exit((int)status);
        }
        if (child < 0) {
            neva_println("ASID_ISOLATION_TEST: FAIL fork");
            sys_exit(1);
        }

        for (int round = 0; round < YIELDS_PER_ITERATION; round++) {
            sys_yield();
            cpu_mask = observe_cpu(cpu_mask);
            if ((cpu_mask & (cpu_mask - 1U)) != 0) migration_observed = 1;
            if (*page != parent_value) {
                neva_println("ASID_ISOLATION_TEST: FAIL parent alias");
                sys_exit(1);
            }
        }
        int child_status = sys_wait((uint32_t)child);
        if (child_status <= 0 || *page != parent_value) {
            neva_println("ASID_ISOLATION_TEST: FAIL child alias");
            sys_exit(1);
        }
        if (((uint32_t)child_status & CHILD_MIGRATED) != 0) {
            migration_observed = 1;
        }
        cpu_mask |= (uint32_t)child_status & CHILD_CPU_MASK;
    }

    if (wait_for_baseline(baseline) < 0) {
        neva_println("ASID_ISOLATION_TEST: FAIL accounting");
        sys_exit(1);
    }

    if (migration_observed) {
        neva_println("ASID_ISOLATION_TEST: MIGRATION PASS");
    } else {
        neva_println("ASID_ISOLATION_TEST: SINGLE CPU");
    }
    neva_println("ASID_ISOLATION_TEST: PASS");
    sys_exit(0);
}
