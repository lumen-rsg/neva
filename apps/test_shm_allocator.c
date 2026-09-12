//
// Verify common-VMA placement for legacy DONTFORK shared-memory mappings.
//

#include "libneva.h"

#define QUIESCE_ROUNDS 128
#define QUIESCE_YIELDS 32
#define TEST_MAPPING_COUNT 8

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
    neva_print("SHM_ALLOCATOR_TEST: FAIL ");
    neva_println(reason);
    sys_exit(1);
}

static int create_and_map(size_t size, uint32_t* handle, uint8_t** address) {
    *handle = sys_shm_create(size);
    if (*handle == NEVA_INVALID_HANDLE || *handle == UINT32_MAX) return -1;
    *address = (uint8_t*)sys_shm_map(*handle);
    return *address && *address != (uint8_t*)UINTPTR_MAX ? 0 : -1;
}

static void warm_allocator(void) {
    uint32_t handle = 0;
    uint8_t* address = NULL;
    if (create_and_map(USER_PAGE_SIZE, &handle, &address) < 0
        || sys_shm_unmap(handle) != 0) {
        sys_exit(1);
    }
    sys_exit(0);
}

static void run_allocator_checks(void) {
    uint64_t baseline[4] = { 0, 0, 0, 0 };
    if (read_memory_info(baseline) < 0) fail("live baseline");

    const size_t sizes[TEST_MAPPING_COUNT] = {
        USER_PAGE_SIZE,
        2 * USER_PAGE_SIZE,
        USER_PAGE_SIZE,
        USER_PAGE_SIZE,
        USER_PAGE_SIZE,
        USER_PAGE_SIZE,
        USER_PAGE_SIZE,
        USER_PAGE_SIZE,
    };
    const uintptr_t offsets[TEST_MAPPING_COUNT] = {
        0,
        USER_PAGE_SIZE,
        3 * USER_PAGE_SIZE,
        4 * USER_PAGE_SIZE,
        5 * USER_PAGE_SIZE,
        6 * USER_PAGE_SIZE,
        7 * USER_PAGE_SIZE,
        8 * USER_PAGE_SIZE,
    };
    uint32_t handles[TEST_MAPPING_COUNT] = { 0 };
    uint8_t* mappings[TEST_MAPPING_COUNT] = { NULL };
    for (int i = 0; i < TEST_MAPPING_COUNT; i++) {
        if (create_and_map(sizes[i], &handles[i], &mappings[i]) < 0
            || (uintptr_t)mappings[i] != USER_SHM_BASE + offsets[i]) {
            fail("bottom-up placement");
        }
    }
    mappings[0][0] = 0x5a;

    int64_t fault = sys_fork();
    if (fault == 0) {
        volatile uint8_t value = mappings[0][0];
        (void)value;
        sys_exit(9);
    }
    if (fault < 0 || sys_wait((uint32_t)fault) != 128 + SIGSEGV
        || mappings[0][0] != 0x5a) {
        fail("DONTFORK mapping");
    }

    uint32_t replacement = sys_shm_create(2 * USER_PAGE_SIZE);
    if (replacement == NEVA_INVALID_HANDLE || replacement == UINT32_MAX
        || sys_shm_map(replacement) != NULL) {
        fail("mapping slot limit");
    }
    if (sys_shm_unmap(handles[1]) != 0) fail("interior unmap");
    handles[1] = 0;
    mappings[1] = (uint8_t*)sys_shm_map(replacement);
    if ((uintptr_t)mappings[1] != USER_SHM_BASE + USER_PAGE_SIZE) {
        fail("interior hole reuse");
    }
    handles[1] = replacement;

    for (int i = 0; i < TEST_MAPPING_COUNT; i++) {
        if (sys_shm_unmap(handles[i]) != 0) fail("cleanup");
    }
    if (wait_for_baseline(baseline) < 0) fail("live accounting");
    sys_exit(0);
}

void main(void) {
    int64_t warmup = sys_fork();
    if (warmup == 0) warm_allocator();
    if (warmup < 0 || sys_wait((uint32_t)warmup) != 0) fail("warmup");

    uint64_t baseline[4] = { 0, 0, 0, 0 };
    if (read_memory_info(baseline) < 0) fail("baseline");

    int64_t child = sys_fork();
    if (child == 0) run_allocator_checks();
    if (child < 0 || sys_wait((uint32_t)child) != 0) fail("child");
    if (wait_for_baseline(baseline) < 0) fail("exit accounting");

    neva_println("SHM_ALLOCATOR_TEST: PASS");
    sys_exit(0);
}
