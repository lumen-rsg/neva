//
// Verify externally backed SHM frames survive fork/exit and are freed once.
//

#include "libneva.h"

#define TEST_PAGE_SIZE 4096U
#define PARENT_VALUE 0x1122334455667788ULL
#define CHILD_VALUE  0x8877665544332211ULL
#define PROBE_VALUE  0xA5A5A5A55A5A5A5AULL

static int read_memory_info(uint64_t info[4]) {
    return sys_rpc(3, SYSTEM_RPC_MEM_INFO,
                   (uint64_t)(uintptr_t)info, 4 * sizeof(uint64_t)) == 4
        ? 0 : -1;
}

void main(void) {
    // Warm the persistent kernel heap arena so its first growth is not
    // mistaken for a leaked user frame in the accounting checks below.
    int64_t warmup = sys_fork();
    if (warmup == 0) sys_exit(0);
    if (warmup < 0 || sys_wait((uint32_t)warmup) != 0) {
        neva_println("PAGE_OWNERSHIP_TEST: FAIL warmup");
        sys_exit(2);
    }

    uint32_t shm_handle = sys_shm_create(TEST_PAGE_SIZE);
    if (shm_handle == 0 || shm_handle == (uint32_t)-1) {
        neva_println("PAGE_OWNERSHIP_TEST: FAIL create");
        sys_exit(2);
    }

    volatile uint64_t* shared = (volatile uint64_t*)sys_shm_map(shm_handle);
    if (shared == NULL || shared == (volatile uint64_t*)(uintptr_t)-1) {
        neva_println("PAGE_OWNERSHIP_TEST: FAIL parent map");
        sys_exit(2);
    }
    *shared = PARENT_VALUE;
    uint64_t before_fork[4] = { 0, 0, 0, 0 };
    if (read_memory_info(before_fork) < 0) {
        neva_println("PAGE_OWNERSHIP_TEST: FAIL initial accounting");
        sys_exit(2);
    }

    int64_t fork_result = sys_fork();
    if (fork_result == 0) {
        volatile uint64_t* child_shared =
            (volatile uint64_t*)sys_shm_map(shm_handle);
        if (child_shared == NULL
            || child_shared == (volatile uint64_t*)(uintptr_t)-1
            || *child_shared != PARENT_VALUE) {
            sys_exit(2);
        }
        *child_shared = CHILD_VALUE;
        // Exit without unmapping. Address-space teardown must drop only the
        // child's mapping; the SHM object and parent's mapping remain valid.
        sys_exit(0);
    }
    if (fork_result < 0) {
        neva_println("PAGE_OWNERSHIP_TEST: FAIL fork");
        sys_exit(2);
    }

    int child_status = sys_wait((uint32_t)fork_result);
    if (child_status != 0 || *shared != CHILD_VALUE) {
        neva_println("PAGE_OWNERSHIP_TEST: FAIL shared lifetime");
        sys_exit(2);
    }

    // Force another physical-frame allocation. If child teardown returned the
    // still-shared frame to PMM, this mapping will reuse it and corrupt the
    // parent's live view.
    uint32_t probe_handle = sys_shm_create(TEST_PAGE_SIZE);
    volatile uint64_t* probe = (volatile uint64_t*)sys_shm_map(probe_handle);
    if (probe_handle == 0 || probe_handle == (uint32_t)-1
        || probe == NULL || probe == (volatile uint64_t*)(uintptr_t)-1) {
        neva_println("PAGE_OWNERSHIP_TEST: FAIL reuse probe");
        sys_exit(2);
    }
    *probe = PROBE_VALUE;
    if (*shared != CHILD_VALUE || sys_shm_unmap(probe_handle) != 0) {
        neva_println("PAGE_OWNERSHIP_TEST: FAIL premature free");
        sys_exit(2);
    }

    uint64_t before_release[4] = { 0, 0, 0, 0 };
    uint64_t after_release[4] = { 0, 0, 0, 0 };
    int before_result = read_memory_info(before_release);
    int unmap_result = sys_shm_unmap(shm_handle);
    int after_result = read_memory_info(after_release);
    uint64_t heap_growth = before_release[1] >= before_fork[1]
        ? before_release[1] - before_fork[1] : 0;
    uint64_t heap_growth_pages = heap_growth / TEST_PAGE_SIZE;
    int accounting_failed = before_result < 0 || unmap_result != 0
        || after_result < 0
        || before_release[1] < before_fork[1]
        || (heap_growth % TEST_PAGE_SIZE) != 0
        || before_release[2] + heap_growth_pages != before_fork[2]
        || after_release[2] != before_release[2] + 1;
    if (accounting_failed) {
        neva_print("PAGE_OWNERSHIP_TEST: counts ");
        neva_print_int(before_fork[2]);
        neva_print(" ");
        neva_print_int(before_release[2]);
        neva_print(" ");
        neva_print_int(after_release[2]);
        neva_print(" unmap=");
        neva_print_int((uint64_t)(int64_t)unmap_result);
        neva_print("\n");
        neva_println("PAGE_OWNERSHIP_TEST: FAIL frame accounting");
        sys_exit(2);
    }

    neva_println("PAGE_OWNERSHIP_TEST: PASS");
    sys_exit(0);
}
