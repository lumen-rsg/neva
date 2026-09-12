//
// Verify transactional C1 munmap behavior and ASID-scoped stale-TLB removal.
//

#include "libneva.h"

#define QUIESCE_ROUNDS 128
#define QUIESCE_YIELDS 32
#define MIGRATION_WORKERS 96
#define MIGRATION_YIELDS 16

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

static uint32_t observe_cpu(uint32_t mask) {
    uint64_t cpu = sys_rpc(3, SYSTEM_RPC_GET_CPU_ID, 0, 0);
    return cpu < 32 ? mask | (1U << cpu) : mask;
}

static void fail(const char* reason) {
    neva_print("MUNMAP_TEST: FAIL ");
    neva_println(reason);
    sys_exit(1);
}

static void stale_tlb_worker(uintptr_t address) {
    const uint32_t flags = VM_MAP_PRIVATE | VM_MAP_ANONYMOUS
        | VM_MAP_INHERIT | VM_MAP_FIXED_NOREPLACE;
    volatile uint64_t* page = (volatile uint64_t*)sys_mmap(
        (void*)address, USER_PAGE_SIZE, VM_PROT_READ | VM_PROT_WRITE,
        flags, 0, 0);
    if (page == NEVA_MAP_FAILED) sys_exit(2);
    *page = 0x4d554e4d4150ULL;

    uint32_t cpu_mask = observe_cpu(0);
    for (int i = 0; i < MIGRATION_YIELDS; i++) {
        sys_yield();
        cpu_mask = observe_cpu(cpu_mask);
    }
    if (sys_munmap((void*)address, USER_PAGE_SIZE) != NEVA_STATUS_OK) {
        sys_exit(3);
    }
    for (int i = 0; i < MIGRATION_YIELDS; i++) {
        sys_yield();
        cpu_mask = observe_cpu(cpu_mask);
    }
    if ((cpu_mask & (cpu_mask - 1U)) != 0) {
        neva_println("MUNMAP_TEST: MIGRATION PASS");
    }

    volatile uint64_t stale = *page;
    (void)stale;
    sys_exit(4);
}

static void run_munmap_checks(void) {
    const uint32_t flags = VM_MAP_PRIVATE | VM_MAP_ANONYMOUS
        | VM_MAP_INHERIT | VM_MAP_FIXED_NOREPLACE;
    const uintptr_t base = USER_MMAP_BASE + 0x00200000ULL;
    uintptr_t overflow = (uintptr_t)-1
        & ~((uintptr_t)USER_PAGE_SIZE - 1);
    uint64_t live_baseline[4] = { 0, 0, 0, 0 };
    if (read_memory_info(live_baseline) < 0) fail("live baseline");

    if (sys_munmap((void*)(base + 1), USER_PAGE_SIZE)
            != NEVA_STATUS_INVALID_ARGUMENT
        || sys_munmap((void*)base, 0) != NEVA_STATUS_INVALID_ARGUMENT
        || sys_munmap((void*)overflow, 2 * USER_PAGE_SIZE)
            != NEVA_STATUS_OVERFLOW
        || sys_munmap((void*)USER_STACK_BASE, USER_PAGE_SIZE)
            != NEVA_STATUS_ACCESS_DENIED) {
        fail("validation");
    }

    uint8_t* mapping = (uint8_t*)sys_mmap(
        (void*)base, 3 * USER_PAGE_SIZE,
        VM_PROT_READ | VM_PROT_WRITE, flags, 0, 0);
    if ((uintptr_t)mapping != base) fail("fixed map");
    mapping[0] = 0x11;
    mapping[USER_PAGE_SIZE] = 0x22;
    mapping[2 * USER_PAGE_SIZE] = 0x33;

    if (sys_munmap(mapping + USER_PAGE_SIZE, USER_PAGE_SIZE)
            != NEVA_STATUS_OK
        || mapping[0] != 0x11
        || mapping[2 * USER_PAGE_SIZE] != 0x33) {
        fail("middle unmap");
    }

    int64_t fault = sys_fork();
    if (fault == 0) {
        volatile uint8_t value = mapping[USER_PAGE_SIZE];
        (void)value;
        sys_exit(9);
    }
    if (fault < 0 || sys_wait((uint32_t)fault) != 128 + SIGSEGV) {
        fail("use after unmap");
    }

    uint8_t* middle = (uint8_t*)sys_mmap(
        (void*)(base + USER_PAGE_SIZE), USER_PAGE_SIZE,
        VM_PROT_READ | VM_PROT_WRITE, flags, 0, 0);
    if ((uintptr_t)middle != base + USER_PAGE_SIZE || middle[0] != 0) {
        fail("middle remap");
    }
    middle[0] = 0x44;

    if (sys_munmap((void*)(base - USER_PAGE_SIZE),
                    5 * USER_PAGE_SIZE) != NEVA_STATUS_OK
        || sys_munmap((void*)(base - USER_PAGE_SIZE),
                      5 * USER_PAGE_SIZE) != NEVA_STATUS_OK) {
        fail("holes");
    }
    if (wait_for_baseline(live_baseline) < 0) {
        fail("live middle accounting");
    }

    uintptr_t stale_address = USER_MMAP_BASE + 0x00400000ULL;
    for (int worker = 0; worker < MIGRATION_WORKERS; worker++) {
        int64_t child = sys_fork();
        if (child == 0) stale_tlb_worker(stale_address);
        if (child < 0 || sys_wait((uint32_t)child) != 128 + SIGSEGV) {
            fail("stale TLB");
        }
    }
    if (wait_for_baseline(live_baseline) < 0) {
        fail("live stale-TLB accounting");
    }
    sys_exit(0);
}

void main(void) {
    int64_t warmup = sys_fork();
    if (warmup == 0) sys_exit(0);
    if (warmup < 0 || sys_wait((uint32_t)warmup) != 0) fail("warmup");

    uint64_t baseline[4] = { 0, 0, 0, 0 };
    if (read_memory_info(baseline) < 0) fail("baseline");

    int64_t child = sys_fork();
    if (child == 0) run_munmap_checks();
    if (child < 0 || sys_wait((uint32_t)child) != 0) fail("child");
    if (wait_for_baseline(baseline) < 0) fail("accounting");

    neva_println("MUNMAP_TEST: PASS");
    sys_exit(0);
}
