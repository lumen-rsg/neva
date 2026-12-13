//
// Verify retained-frame C1 mprotect transitions and SMP permission shootdown.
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
    neva_print("MPROTECT_TEST: FAIL ");
    neva_println(reason);
    sys_exit(1);
}

static void stale_permission_worker(uintptr_t address) {
    const uint32_t flags = VM_MAP_PRIVATE | VM_MAP_ANONYMOUS
        | VM_MAP_INHERIT | VM_MAP_FIXED_NOREPLACE;
    volatile uint64_t* page = (volatile uint64_t*)sys_mmap(
        (void*)address, USER_PAGE_SIZE, VM_PROT_READ | VM_PROT_WRITE,
        flags, 0, 0);
    if (page == NEVA_MAP_FAILED) sys_exit(2);
    *page = 0x50524f54454354ULL;

    uint32_t cpu_mask = observe_cpu(0);
    for (int i = 0; i < MIGRATION_YIELDS; i++) {
        sys_yield();
        cpu_mask = observe_cpu(cpu_mask);
    }
    if (sys_mprotect((void*)address, USER_PAGE_SIZE, VM_PROT_READ)
        != NEVA_STATUS_OK) {
        sys_exit(3);
    }
    for (int i = 0; i < MIGRATION_YIELDS; i++) {
        sys_yield();
        cpu_mask = observe_cpu(cpu_mask);
    }
    if ((cpu_mask & (cpu_mask - 1U)) != 0) {
        neva_println("MPROTECT_TEST: MIGRATION PASS");
    }

    *page = 0xdeadbeefULL;
    sys_exit(4);
}

static void run_mprotect_checks(void) {
    const uint32_t flags = VM_MAP_PRIVATE | VM_MAP_ANONYMOUS
        | VM_MAP_INHERIT | VM_MAP_FIXED_NOREPLACE;
    const uintptr_t base = USER_MMAP_BASE + 0x00600000ULL;
    uintptr_t overflow = (uintptr_t)-1
        & ~((uintptr_t)USER_PAGE_SIZE - 1);
    uint64_t live_baseline[4] = { 0, 0, 0, 0 };
    if (read_memory_info(live_baseline) < 0) fail("live baseline");

    if (sys_mprotect((void*)(base + 1), USER_PAGE_SIZE, VM_PROT_READ)
            != NEVA_STATUS_INVALID_ARGUMENT
        || sys_mprotect((void*)base, 0, VM_PROT_READ)
            != NEVA_STATUS_INVALID_ARGUMENT
        || sys_mprotect((void*)overflow, 2 * USER_PAGE_SIZE, VM_PROT_READ)
            != NEVA_STATUS_OVERFLOW
        || sys_mprotect((void*)USER_STACK_BASE, USER_PAGE_SIZE,
                        VM_PROT_READ) != NEVA_STATUS_ACCESS_DENIED
        || sys_mprotect((void*)base, USER_PAGE_SIZE, VM_PROT_WRITE)
            != NEVA_STATUS_INVALID_ARGUMENT
        || sys_mprotect((void*)base, USER_PAGE_SIZE,
                        VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXEC)
            != NEVA_STATUS_ACCESS_DENIED
        || sys_mprotect((void*)base, USER_PAGE_SIZE, VM_PROT_READ)
            != NEVA_STATUS_NOT_FOUND) {
        fail("validation");
    }

    uint8_t* mapping = (uint8_t*)sys_mmap(
        (void*)base, 3 * USER_PAGE_SIZE,
        VM_PROT_READ | VM_PROT_WRITE, flags, 0, 0);
    if ((uintptr_t)mapping != base) fail("map");
    if (sys_mprotect(mapping, USER_PAGE_SIZE,
                     VM_PROT_READ | VM_PROT_EXEC)
        != NEVA_STATUS_OK
        || sys_mprotect(mapping, USER_PAGE_SIZE,
                        VM_PROT_READ | VM_PROT_WRITE)
            != NEVA_STATUS_OK) {
        fail("anonymous W^X execute toggle");
    }
    mapping[0] = 0x11;
    mapping[USER_PAGE_SIZE] = 0x22;
    mapping[2 * USER_PAGE_SIZE] = 0x33;

    if (sys_mprotect(mapping + USER_PAGE_SIZE, USER_PAGE_SIZE,
                     VM_PROT_READ) != NEVA_STATUS_OK
        || mapping[USER_PAGE_SIZE] != 0x22) {
        fail("read-only transition");
    }
    int64_t write_fault = sys_fork();
    if (write_fault == 0) {
        mapping[USER_PAGE_SIZE] = 0x99;
        sys_exit(9);
    }
    if (write_fault < 0 || sys_wait((uint32_t)write_fault) != 128 + SIGSEGV) {
        fail("read-only write fault");
    }

    if (sys_mprotect(mapping + USER_PAGE_SIZE, USER_PAGE_SIZE,
                     VM_PROT_READ | VM_PROT_WRITE) != NEVA_STATUS_OK) {
        fail("write restore");
    }
    mapping[USER_PAGE_SIZE] = 0x44;

    if (sys_mprotect(mapping, 3 * USER_PAGE_SIZE, VM_PROT_NONE)
        != NEVA_STATUS_OK) {
        fail("PROT_NONE transition");
    }
    int64_t none_fault = sys_fork();
    if (none_fault == 0) {
        volatile uint8_t value = mapping[0];
        (void)value;
        sys_exit(9);
    }
    if (none_fault < 0 || sys_wait((uint32_t)none_fault) != 128 + SIGSEGV) {
        fail("PROT_NONE access");
    }
    int64_t retained_child = sys_fork();
    if (retained_child == 0) {
        if (sys_mprotect(mapping, 3 * USER_PAGE_SIZE,
                         VM_PROT_READ | VM_PROT_WRITE) != NEVA_STATUS_OK
            || mapping[0] != 0x11 || mapping[USER_PAGE_SIZE] != 0x44
            || mapping[2 * USER_PAGE_SIZE] != 0x33) {
            sys_exit(2);
        }
        mapping[0] = 0xaa;
        sys_exit(0);
    }
    if (retained_child < 0 || sys_wait((uint32_t)retained_child) != 0) {
        fail("retained fork");
    }
    if (sys_mprotect(mapping, 3 * USER_PAGE_SIZE, VM_PROT_READ)
            != NEVA_STATUS_OK
        || mapping[0] != 0x11 || mapping[USER_PAGE_SIZE] != 0x44
        || mapping[2 * USER_PAGE_SIZE] != 0x33) {
        fail("retained restore");
    }

    uintptr_t none_address = base + 0x00100000ULL;
    uint8_t* none = (uint8_t*)sys_mmap(
        (void*)none_address, USER_PAGE_SIZE, VM_PROT_NONE, flags, 0, 0);
    if ((uintptr_t)none != none_address
        || sys_mprotect(none, USER_PAGE_SIZE,
                        VM_PROT_READ | VM_PROT_WRITE) != NEVA_STATUS_OK
        || none[0] != 0) {
        fail("initial PROT_NONE");
    }
    none[0] = 0x5a;
    if (sys_mprotect(none, USER_PAGE_SIZE, VM_PROT_NONE) != NEVA_STATUS_OK
        || sys_mprotect(none, USER_PAGE_SIZE, VM_PROT_READ) != NEVA_STATUS_OK
        || none[0] != 0x5a) {
        fail("PROT_NONE contents");
    }

    uintptr_t dontfork_address = base + 0x00200000ULL;
    uint32_t dontfork_flags = VM_MAP_PRIVATE | VM_MAP_ANONYMOUS
        | VM_MAP_DONTFORK | VM_MAP_FIXED_NOREPLACE;
    uint8_t* dontfork = (uint8_t*)sys_mmap(
        (void*)dontfork_address, USER_PAGE_SIZE,
        VM_PROT_READ | VM_PROT_WRITE, dontfork_flags, 0, 0);
    if ((uintptr_t)dontfork != dontfork_address) fail("DONTFORK map");
    dontfork[0] = 0x6b;
    int64_t fork_child = sys_fork();
    if (fork_child == 0) {
        sys_exit(sys_mprotect((void*)dontfork_address, USER_PAGE_SIZE,
                              VM_PROT_READ) == NEVA_STATUS_NOT_FOUND ? 0 : 1);
    }
    if (fork_child < 0 || sys_wait((uint32_t)fork_child) != 0
        || dontfork[0] != 0x6b) {
        fail("DONTFORK");
    }

    if (sys_munmap(mapping, 3 * USER_PAGE_SIZE) != NEVA_STATUS_OK
        || sys_munmap(none, USER_PAGE_SIZE) != NEVA_STATUS_OK
        || sys_munmap(dontfork, USER_PAGE_SIZE) != NEVA_STATUS_OK) {
        fail("cleanup");
    }
    if (wait_for_baseline(live_baseline) < 0) fail("live accounting");

    uintptr_t stale_address = USER_MMAP_BASE + 0x00a00000ULL;
    for (int worker = 0; worker < MIGRATION_WORKERS; worker++) {
        int64_t child = sys_fork();
        if (child == 0) stale_permission_worker(stale_address);
        if (child < 0 || sys_wait((uint32_t)child) != 128 + SIGSEGV) {
            fail("stale permission");
        }
    }
    if (wait_for_baseline(live_baseline) < 0) {
        fail("stale permission accounting");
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
    if (child == 0) run_mprotect_checks();
    if (child < 0 || sys_wait((uint32_t)child) != 0) fail("child");
    if (wait_for_baseline(baseline) < 0) fail("accounting");

    neva_println("MPROTECT_TEST: PASS");
    sys_exit(0);
}
