#include "libneva.h"

#define TEST_PAGES 16U
#define QUIESCE_ROUNDS 128
#define QUIESCE_YIELDS 32

static int read_memory_info(uint64_t info[4]) {
    return sys_rpc(3, SYSTEM_RPC_MEM_INFO, (uint64_t)(uintptr_t)info,
                   4 * sizeof(uint64_t)) == 4 ? 0 : -1;
}

static int wait_for_baseline(const uint64_t baseline[4]) {
    uint64_t current[4] = { 0, 0, 0, 0 };
    for (int round = 0; round < QUIESCE_ROUNDS; round++) {
        for (int i = 0; i < QUIESCE_YIELDS; i++) sys_yield();
        if (read_memory_info(current) == 0
            && current[0] == baseline[0] && current[2] == baseline[2]) {
            return 0;
        }
    }
    neva_print("DEMAND_PAGING_TEST: baseline heap/free ");
    neva_print_int(baseline[0]);
    neva_print("/");
    neva_print_int(baseline[2]);
    neva_print(" current ");
    neva_print_int(current[0]);
    neva_print("/");
    neva_print_int(current[2]);
    neva_println("");
    return -1;
}

static void fail(const char* reason) {
    neva_print("DEMAND_PAGING_TEST: FAIL ");
    neva_println(reason);
    sys_exit(1);
}

static uint8_t* map_private(void* hint, size_t length) {
    return (uint8_t*)sys_mmap(
        hint, length, VM_PROT_READ | VM_PROT_WRITE,
        VM_MAP_PRIVATE | VM_MAP_ANONYMOUS | VM_MAP_INHERIT,
        0, 0);
}

static void expect_segv_read(uintptr_t address) {
    volatile uint8_t value = *(volatile uint8_t*)address;
    (void)value;
    sys_exit(99);
}

static void expect_segv_write(uint8_t* address) {
    *address = 0x5a;
    sys_exit(99);
}

static void expect_segv_execute(void) {
    uint32_t* page = (uint32_t*)map_private(NULL, USER_PAGE_SIZE);
    if (page == (uint32_t*)NEVA_MAP_FAILED) sys_exit(98);
    page[0] = 0xD65F03C0U; // ret
    ((void (*)(void))(uintptr_t)page)();
    sys_exit(99);
}

static int child_faults(void (*probe)(void)) {
    int64_t child = sys_fork();
    if (child == 0) probe();
    return child > 0 && sys_wait((uint32_t)child) == 128 + SIGSEGV ? 0 : -1;
}

static void probe_guard(void) {
    expect_segv_read(USER_STACK_GUARD_BASE);
}

static void probe_execute(void) {
    expect_segv_execute();
}

static uint8_t* g_read_only;

static void probe_read_only_write(void) {
    expect_segv_write(g_read_only);
}

static void run_checks(void) {
    const uint32_t fixed_flags = VM_MAP_PRIVATE | VM_MAP_ANONYMOUS
        | VM_MAP_INHERIT | VM_MAP_FIXED_NOREPLACE;
    uint8_t* anchor = (uint8_t*)sys_mmap(
        (void*)(USER_MMAP_TOP - USER_PAGE_SIZE), USER_PAGE_SIZE,
        VM_PROT_READ | VM_PROT_WRITE, fixed_flags, 0, 0);
    if ((uintptr_t)anchor != USER_MMAP_TOP - USER_PAGE_SIZE) {
        fail("anchor map");
    }
    anchor[0] = 0x31;

    uint64_t before[4] = { 0, 0, 0, 0 };
    uint64_t after_map[4] = { 0, 0, 0, 0 };
    uint64_t after_touch[4] = { 0, 0, 0, 0 };
    if (read_memory_info(before) < 0) fail("baseline");

    uint8_t* mapping = map_private(NULL, TEST_PAGES * USER_PAGE_SIZE);
    if (mapping == (uint8_t*)NEVA_MAP_FAILED
        || read_memory_info(after_map) < 0
        || after_map[2] != before[2]) {
        fail("reservation allocated a frame");
    }
    if (mapping[0] != 0) fail("first-touch zero fill");
    mapping[0] = 0x7a;
    if (read_memory_info(after_touch) < 0
        || after_touch[2] + 1 != before[2]) {
        fail("first touch frame count");
    }

    uint8_t* copy_target = map_private(NULL, 2 * USER_PAGE_SIZE);
    if (copy_target == (uint8_t*)NEVA_MAP_FAILED
        || read_memory_info(before) < 0
        || sys_rpc(3, SYSTEM_RPC_MEM_INFO,
                   (uint64_t)(uintptr_t)(copy_target + USER_PAGE_SIZE - 16),
                   4 * sizeof(uint64_t)) != 4
        || read_memory_info(after_touch) < 0
        || after_touch[2] + 2 != before[2]) {
        fail("cross-page lazy user copy");
    }

    uint8_t* rejected = map_private(NULL, 2 * USER_PAGE_SIZE);
    if (rejected == (uint8_t*)NEVA_MAP_FAILED
        || sys_mprotect(rejected + USER_PAGE_SIZE, USER_PAGE_SIZE,
                        VM_PROT_READ) != NEVA_STATUS_OK
        || read_memory_info(before) < 0
        || sys_rpc(3, SYSTEM_RPC_MEM_INFO,
                   (uint64_t)(uintptr_t)(rejected + USER_PAGE_SIZE - 16),
                   4 * sizeof(uint64_t)) != (uint64_t)-1
        || read_memory_info(after_map) < 0
        || after_map[2] != before[2]) {
        fail("invalid later copy page allocated earlier page");
    }

    int64_t quota = sys_mmap_raw(
        NULL, VM_LIMIT_COMMITTED_PRIVATE_PAGES * USER_PAGE_SIZE,
        VM_PROT_READ | VM_PROT_WRITE,
        VM_MAP_PRIVATE | VM_MAP_ANONYMOUS | VM_MAP_INHERIT, 0, 0);
    if (quota != NEVA_STATUS_QUOTA_EXCEEDED) fail("commit quota boundary");

    g_read_only = (uint8_t*)sys_mmap(
        NULL, USER_PAGE_SIZE, VM_PROT_READ,
        VM_MAP_PRIVATE | VM_MAP_ANONYMOUS | VM_MAP_INHERIT, 0, 0);
    if (g_read_only == (uint8_t*)NEVA_MAP_FAILED
        || child_faults(probe_guard) < 0
        || child_faults(probe_read_only_write) < 0
        || child_faults(probe_execute) < 0) {
        fail("fault classification");
    }
    sys_exit(0);
}

void main(void) {
    uint64_t baseline[4] = { 0, 0, 0, 0 };
    if (read_memory_info(baseline) < 0) fail("parent baseline");
    int64_t child = sys_fork();
    if (child == 0) run_checks();
    if (child < 0 || sys_wait((uint32_t)child) != 0
        || wait_for_baseline(baseline) < 0) {
        fail("exit accounting");
    }
    neva_println("DEMAND_PAGING_TEST: PASS");
    sys_exit(0);
}
