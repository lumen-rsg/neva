//
// Verify transactional C1 process-break growth, shrink, and accounting.
//

#include "libneva.h"

#define QUIESCE_ROUNDS 128
#define QUIESCE_YIELDS 32
#define STRESS_CYCLES 2048

static int read_memory_info(uint64_t info[4]) {
    return sys_rpc(3, SYSTEM_RPC_MEM_INFO, (uint64_t)(uintptr_t)info,
                   4 * sizeof(uint64_t)) == 4 ? 0 : -1;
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

static void fail(const char* reason) {
    neva_print("SBRK_TEST: FAIL ");
    neva_println(reason);
    sys_exit(1);
}

static void run_sbrk_checks(void) {
    uint8_t* floor = (uint8_t*)sys_sbrk(0);
    if (floor == (uint8_t*)UINTPTR_MAX
        || sys_sbrk((intptr_t)USER_DEFAULT_BRK_RESERVE + 1)
            != (void*)UINTPTR_MAX
        || sys_sbrk(-1) != (void*)UINTPTR_MAX
        || sys_sbrk(INTPTR_MIN) != (void*)UINTPTR_MAX
        || sys_sbrk(0) != floor) {
        fail("bounds");
    }

    if (sys_sbrk(1) != floor || floor[0] != 0) fail("first byte growth");
    floor[0] = 0x31;
    if (sys_sbrk(27) != floor + 1 || floor[27] != 0) {
        fail("same-page growth");
    }
    floor[27] = 0x72;

    if (sys_sbrk(USER_PAGE_SIZE + 10) != floor + 28
        || floor[USER_PAGE_SIZE] != 0
        || floor[USER_PAGE_SIZE + 37] != 0) {
        fail("multi-page growth");
    }
    floor[USER_PAGE_SIZE] = 0x93;

    uint8_t* expanded = floor + USER_PAGE_SIZE + 38;
    if (sys_sbrk(-(intptr_t)(USER_PAGE_SIZE + 10)) != expanded
        || sys_sbrk(0) != floor + 28
        || floor[0] != 0x31
        || floor[27] != 0x72) {
        fail("partial-page shrink");
    }

    if (sys_sbrk(USER_PAGE_SIZE + 10) != floor + 28
        || floor[0] != 0x31
        || floor[27] != 0x72
        || floor[USER_PAGE_SIZE] != 0
        || floor[USER_PAGE_SIZE + 37] != 0) {
        fail("partial-page regrowth");
    }
    if (sys_sbrk(-(intptr_t)(USER_PAGE_SIZE + 38)) != expanded
        || sys_sbrk(0) != floor) {
        fail("return to floor");
    }

    int64_t fault = sys_fork();
    if (fault == 0) {
        volatile uint8_t value = floor[0];
        (void)value;
        sys_exit(9);
    }
    if (fault < 0 || sys_wait((uint32_t)fault) != 128 + SIGSEGV) {
        fail("shrink revocation");
    }

    uint64_t baseline[4] = { 0, 0, 0, 0 };
    if (read_memory_info(baseline) < 0) fail("live baseline");
    for (int cycle = 0; cycle < STRESS_CYCLES; cycle++) {
        uint8_t* page = (uint8_t*)sys_sbrk(USER_PAGE_SIZE + 1);
        if (page != floor || page[0] != 0 || page[USER_PAGE_SIZE] != 0) {
            fail("stress growth");
        }
        page[0] = (uint8_t)cycle;
        page[USER_PAGE_SIZE] = (uint8_t)(cycle >> 8);
        if (sys_sbrk(-(intptr_t)(USER_PAGE_SIZE + 1))
                != floor + USER_PAGE_SIZE + 1
            || sys_sbrk(0) != floor) {
            fail("stress shrink");
        }
    }
    if (wait_for_baseline(baseline) < 0) fail("live accounting");
    sys_exit(0);
}

void main(void) {
    int64_t warmup = sys_fork();
    if (warmup == 0) sys_exit(0);
    if (warmup < 0 || sys_wait((uint32_t)warmup) != 0) fail("warmup");

    uint64_t baseline[4] = { 0, 0, 0, 0 };
    if (read_memory_info(baseline) < 0) fail("baseline");

    int64_t child = sys_fork();
    if (child == 0) run_sbrk_checks();
    if (child < 0 || sys_wait((uint32_t)child) != 0) fail("child");
    if (wait_for_baseline(baseline) < 0) fail("exit accounting");

    neva_println("SBRK_TEST: PASS");
    sys_exit(0);
}
