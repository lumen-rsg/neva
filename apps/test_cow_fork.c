//
// Item C3 copy-on-write fork integration coverage.
//

#include "libneva.h"

#define COW_PAGES 256U
#define COW_BYTES (COW_PAGES * USER_PAGE_SIZE)
// The current deep-copied kernel/user page-table hierarchy costs about 76
// frames for this image. Eager data duplication would add all 256 test pages.
#define MAX_FORK_PRIVATE_DELTA 128U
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
    return -1;
}

static void fail(const char* reason) {
    neva_print("COW_FORK_TEST: FAIL ");
    neva_println(reason);
    sys_exit(1);
}

static uint8_t initial_value(size_t page) {
    return (uint8_t)((page * 37U + 0x29U) & 0xFFU);
}

static int verify_pages(volatile uint8_t* mapping, int divergent,
                        uint8_t writer) {
    for (size_t page = 0; page < COW_PAGES; page++) {
        uint8_t expected = divergent
            ? (uint8_t)(writer ^ (uint8_t)page) : initial_value(page);
        if (mapping[page * USER_PAGE_SIZE] != expected) return -1;
    }
    return 0;
}

static void write_pages(volatile uint8_t* mapping, uint8_t writer) {
    for (int round = 0; round < 4; round++) {
        for (size_t page = 0; page < COW_PAGES; page++) {
            mapping[page * USER_PAGE_SIZE] = writer ^ (uint8_t)page;
            if ((page & 15U) == 0) sys_yield();
        }
    }
}

static void write_read_only_image(void) {
    volatile uint8_t* code = (volatile uint8_t*)(uintptr_t)write_read_only_image;
    *code = (uint8_t)(*code ^ 1U);
    sys_exit(99);
}

static void warm_allocator(void) {
    sys_exit(0);
}

void main(void) {
    int64_t warmup = sys_fork();
    if (warmup == 0) warm_allocator();
    if (warmup < 0 || sys_wait((uint32_t)warmup) != 0) fail("warmup");

    uint64_t baseline[4] = { 0, 0, 0, 0 };
    if (read_memory_info(baseline) < 0) fail("baseline");

    volatile uint8_t* mapping = (volatile uint8_t*)sys_mmap(
        NULL, COW_BYTES, VM_PROT_READ | VM_PROT_WRITE,
        VM_MAP_PRIVATE | VM_MAP_ANONYMOUS | VM_MAP_INHERIT, 0, 0);
    if (mapping == (volatile uint8_t*)NEVA_MAP_FAILED) fail("mapping");
    for (size_t page = 0; page < COW_PAGES; page++) {
        mapping[page * USER_PAGE_SIZE] = initial_value(page);
    }

    uint64_t before_fork[4] = { 0, 0, 0, 0 };
    uint64_t during_fork[4] = { 0, 0, 0, 0 };
    if (read_memory_info(before_fork) < 0) fail("fork baseline");
    int64_t child = sys_fork();
    if (child == 0) {
        sys_sleep(200);
        sys_exit(verify_pages(mapping, 0, 0) == 0 ? 0 : 2);
    }
    if (child < 0 || read_memory_info(during_fork) < 0) {
        fail("fork observation");
    }
    uint64_t fork_delta = before_fork[2] >= during_fork[2]
        ? before_fork[2] - during_fork[2] : UINT64_MAX;
    int child_status = sys_wait((uint32_t)child);
    if (fork_delta > MAX_FORK_PRIVATE_DELTA || child_status != 0
        || verify_pages(mapping, 0, 0) < 0) {
        neva_print("COW_FORK_TEST: fork delta/status ");
        neva_print_int(fork_delta);
        neva_print("/");
        neva_print_int((uint64_t)(int64_t)child_status);
        neva_println("");
        fail("eager data duplication");
    }
    neva_println("COW_FORK_TEST: SHARE PASS");

    child = sys_fork();
    if (child == 0) {
        write_pages(mapping, 0xC3U);
        sys_exit(verify_pages(mapping, 1, 0xC3U) == 0 ? 0 : 3);
    }
    if (child < 0) fail("concurrent fork");
    write_pages(mapping, 0x5AU);
    if (verify_pages(mapping, 1, 0x5AU) < 0
        || sys_wait((uint32_t)child) != 0
        || verify_pages(mapping, 1, 0x5AU) < 0) {
        fail("concurrent divergence");
    }
    neva_println("COW_FORK_TEST: RACE PASS");

    child = sys_fork();
    if (child == 0) write_read_only_image();
    if (child < 0 || sys_wait((uint32_t)child) != 128 + SIGSEGV) {
        fail("read-only image became writable");
    }

    child = sys_fork();
    if (child == 0) {
        if (neva_exec_path_compat("true", NULL, 0) == -1) sys_exit(4);
        sys_exit(4);
    }
    if (child < 0 || sys_wait((uint32_t)child) != 0) fail("child exec");

    int64_t intermediate = sys_fork();
    if (intermediate == 0) {
        int64_t orphan = sys_fork();
        if (orphan == 0) {
            sys_sleep(50);
            if (verify_pages(mapping, 1, 0x5AU) < 0) sys_exit(5);
            mapping[0] = 0xE1U;
            if (mapping[0] != 0xE1U) sys_exit(5);
            neva_println("COW_FORK_TEST: ORPHAN PASS");
            sys_exit(0);
        }
        sys_exit(orphan > 0 ? 0 : 5);
    }
    if (intermediate < 0 || sys_wait((uint32_t)intermediate) != 0) {
        fail("parent-first setup");
    }
    sys_sleep(250);
    if (verify_pages(mapping, 1, 0x5AU) < 0
        || sys_munmap((void*)mapping, COW_BYTES) != NEVA_STATUS_OK
        || wait_for_baseline(baseline) < 0) {
        fail("parent-first cleanup");
    }

    neva_println("COW_FORK_TEST: PASS");
    sys_exit(0);
}
