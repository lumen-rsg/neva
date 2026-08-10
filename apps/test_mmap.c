//
// Verify the first C1 anonymous-private mmap slice from EL0.
//

#include "libneva.h"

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
            && current[0] == baseline[0]
            && current[2] == baseline[2]) {
            return 0;
        }
    }
    return -1;
}

static void fail(const char* reason) {
    neva_print("MMAP_TEST: FAIL ");
    neva_println(reason);
    sys_exit(1);
}

static void run_mmap_checks(void) {
    const uint32_t flags = VM_MAP_PRIVATE | VM_MAP_ANONYMOUS
        | VM_MAP_INHERIT;

    if (sys_mmap_raw(NULL, 0, VM_PROT_READ, flags, 0, 0)
            != NEVA_STATUS_INVALID_ARGUMENT
        || sys_mmap_raw(NULL, USER_PAGE_SIZE, VM_PROT_WRITE, flags, 0, 0)
            != NEVA_STATUS_INVALID_ARGUMENT
        || sys_mmap_raw(NULL, USER_PAGE_SIZE,
                        VM_PROT_READ | VM_PROT_EXEC, flags, 0, 0)
            != NEVA_STATUS_ACCESS_DENIED
        || sys_mmap_raw(NULL, USER_PAGE_SIZE, VM_PROT_READ,
                        VM_MAP_SHARED | VM_MAP_ANONYMOUS | VM_MAP_INHERIT,
                        0, 0) != NEVA_STATUS_NOT_SUPPORTED
        || sys_mmap_raw(NULL, USER_PAGE_SIZE, VM_PROT_READ, flags, 7, 0)
            != NEVA_STATUS_INVALID_ARGUMENT) {
        fail("validation");
    }

    uint8_t* first = (uint8_t*)sys_mmap(
        NULL, USER_PAGE_SIZE + 1, VM_PROT_READ | VM_PROT_WRITE,
        flags, 0, 0);
    if (first == NEVA_MAP_FAILED
        || (uintptr_t)first != USER_MMAP_TOP - 2 * USER_PAGE_SIZE
        || first[0] != 0 || first[USER_PAGE_SIZE] != 0
        || first[2 * USER_PAGE_SIZE - 1] != 0) {
        fail("top-down or zero fill");
    }
    first[0] = 0x3c;
    first[USER_PAGE_SIZE] = 0xa5;

    const uint8_t* second = (const uint8_t*)sys_mmap(
        NULL, USER_PAGE_SIZE, VM_PROT_READ, flags, 0, 0);
    if (second == NEVA_MAP_FAILED
        || (uintptr_t)second != USER_MMAP_TOP - 3 * USER_PAGE_SIZE
        || second[0] != 0) {
        fail("second top-down mapping");
    }

    uintptr_t raw_hint = USER_MMAP_BASE + USER_PAGE_SIZE + 37;
    uint8_t* hinted = (uint8_t*)sys_mmap(
        (void*)raw_hint, USER_PAGE_SIZE, VM_PROT_READ | VM_PROT_WRITE,
        flags, 0, 0);
    if ((uintptr_t)hinted != USER_MMAP_BASE + USER_PAGE_SIZE) {
        fail("rounded hint");
    }
    hinted[0] = 0x71;

    if (sys_mmap_raw(first, USER_PAGE_SIZE, VM_PROT_READ,
                     flags | VM_MAP_FIXED_NOREPLACE, 0, 0)
            != NEVA_STATUS_ALREADY_EXISTS
        || sys_mmap_raw((void*)(USER_STACK_BASE), USER_PAGE_SIZE,
                        VM_PROT_READ,
                        flags | VM_MAP_FIXED_NOREPLACE, 0, 0)
            != NEVA_STATUS_ACCESS_DENIED) {
        fail("fixed noreplace");
    }

    uint8_t* fallback = (uint8_t*)sys_mmap(
        first, USER_PAGE_SIZE, VM_PROT_READ | VM_PROT_WRITE,
        flags, 0, 0);
    if ((uintptr_t)fallback != USER_MMAP_TOP - 4 * USER_PAGE_SIZE) {
        fail("colliding hint fallback");
    }

    void* inaccessible = sys_mmap(
        NULL, USER_PAGE_SIZE, VM_PROT_NONE, flags, 0, 0);
    if ((uintptr_t)inaccessible != USER_MMAP_TOP - 5 * USER_PAGE_SIZE) {
        fail("PROT_NONE mapping");
    }

    int64_t child = sys_fork();
    if (child == 0) {
        first[0] = 0xd2;
        hinted[0] = 0x18;
        sys_exit(first[USER_PAGE_SIZE] == 0xa5 ? 0 : 1);
    }
    if (child < 0 || sys_wait((uint32_t)child) != 0
        || first[0] != 0x3c || hinted[0] != 0x71) {
        fail("fork isolation");
    }
    sys_exit(0);
}

void main(void) {
    int64_t warmup = sys_fork();
    if (warmup == 0) sys_exit(0);
    if (warmup < 0 || sys_wait((uint32_t)warmup) != 0) {
        fail("warmup");
    }

    uint64_t baseline[4] = { 0, 0, 0, 0 };
    if (read_memory_info(baseline) < 0) fail("baseline");

    int64_t child = sys_fork();
    if (child == 0) run_mmap_checks();
    if (child < 0 || sys_wait((uint32_t)child) != 0) {
        fail("child");
    }
    if (wait_for_baseline(baseline) < 0) fail("accounting");

    neva_println("MMAP_TEST: PASS");
    sys_exit(0);
}
