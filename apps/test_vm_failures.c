//
// VM test-kernel matrix for transactional allocation-failure rollback.
//

#include "libneva.h"

#define VM_FAILURE_METADATA   1U
#define VM_FAILURE_DATA_PAGE  2U
#define VM_FAILURE_PAGE_TABLE 3U
#define VM_FAILURE_FRAME_REFERENCE 4U
#define SYSTEM_RPC_VM_FAILURE_ARM   0xF100U
#define SYSTEM_RPC_VM_FAILURE_STATE 0xF101U
#define SYSTEM_RPC_VM_PAGE_STATE    0xF102U

#define TEST_BASE (USER_MMAP_BASE + 0x02000000ULL)
#define TWO_MIB   0x00200000ULL

static uint32_t g_system;
static uint32_t g_executable;

static int read_memory_info(uint64_t info[4]) {
    return sys_rpc(g_system, SYSTEM_RPC_MEM_INFO, (uint64_t)(uintptr_t)info,
                   4 * sizeof(uint64_t)) == 4 ? 0 : -1;
}

static int memory_unchanged(const uint64_t before[4]) {
    uint64_t after[4] = { 0, 0, 0, 0 };
    int unchanged = read_memory_info(after) == 0
        && after[0] == before[0] && after[2] == before[2];
    if (!unchanged) {
        neva_print("VM_MEMORY_DIAG: heap=");
        neva_print_int(before[0]);
        neva_putc('/');
        neva_print_int(after[0]);
        neva_print(" free=");
        neva_print_int(before[2]);
        neva_putc('/');
        neva_print_int(after[2]);
        neva_putc('\n');
    }
    return unchanged;
}

static int arm_failure(uint32_t kind, uint32_t fail_on_match) {
    return sys_rpc(g_system, SYSTEM_RPC_VM_FAILURE_ARM,
                   kind, fail_on_match) == 0 ? 0 : -1;
}

static int failure_consumed(void) {
    return sys_rpc(g_system, SYSTEM_RPC_VM_FAILURE_STATE, 0, 0) == 0 ? 0 : -1;
}

static uint64_t page_state(uintptr_t address) {
    return sys_rpc(g_system, SYSTEM_RPC_VM_PAGE_STATE, address, 0);
}

static volatile uint32_t g_sigbus_count;

static void sigbus_handler(int signal) {
    if (signal == SIGBUS) g_sigbus_count++;
}

static void fault_read(uintptr_t address) {
    uint32_t value;
    __asm__ volatile("ldrb %w0, [%1]" : "=r"(value) : "r"(address) : "memory");
    (void)value;
}

static void fail(const char* reason) {
    neva_print("VM_FAILURE_TEST: FAIL ");
    neva_println(reason);
    sys_exit(1);
}

static uint8_t* fixed_map(uintptr_t address, size_t length) {
    const uint32_t flags = VM_MAP_PRIVATE | VM_MAP_ANONYMOUS
        | VM_MAP_INHERIT | VM_MAP_FIXED_NOREPLACE;
    return (uint8_t*)sys_mmap((void*)address, length,
                              VM_PROT_READ | VM_PROT_WRITE,
                              flags, 0, 0);
}

static void test_lazy_fault_failure(uint32_t kind, uint32_t fail_on_match,
                                    uintptr_t address, const char* reason) {
    uint8_t* mapping = fixed_map(address, 2 * USER_PAGE_SIZE);
    uint64_t before[4] = { 0, 0, 0, 0 };
    uint64_t after[4] = { 0, 0, 0, 0 };
    if ((uintptr_t)mapping != address || read_memory_info(before) < 0
        || arm_failure(kind, fail_on_match) < 0) {
        fail(reason);
    }
    if (fail_on_match > 1) {
        fault_read((uintptr_t)mapping);
        if (read_memory_info(before) < 0) fail(reason);
    }
    g_sigbus_count = 0;
    uintptr_t failed_page = (uintptr_t)mapping
        + (fail_on_match > 1 ? USER_PAGE_SIZE : 0);
    fault_read(failed_page);
    if (g_sigbus_count != 1 || failure_consumed() < 0
        || read_memory_info(after) < 0
        || after[0] != before[0] || after[2] != before[2]) {
        fail(reason);
    }
    fault_read(failed_page);
    if (*(volatile uint8_t*)failed_page != 0
        || sys_munmap(mapping, 2 * USER_PAGE_SIZE) != NEVA_STATUS_OK) {
        fail(reason);
    }
}

static void test_mmap_failures(void) {
    const uint32_t flags = VM_MAP_PRIVATE | VM_MAP_ANONYMOUS
        | VM_MAP_INHERIT | VM_MAP_FIXED_NOREPLACE;
    uint64_t before[4] = { 0, 0, 0, 0 };
    if (read_memory_info(before) < 0
        || arm_failure(VM_FAILURE_METADATA, 1) < 0
        || sys_mmap_raw((void*)TEST_BASE, USER_PAGE_SIZE,
                        VM_PROT_READ | VM_PROT_WRITE, flags, 0, 0)
            != NEVA_STATUS_NO_MEMORY
        || failure_consumed() < 0 || !memory_unchanged(before)) {
        fail("mmap metadata rollback");
    }
    uint8_t* probe = fixed_map(TEST_BASE, USER_PAGE_SIZE);
    if ((uintptr_t)probe != TEST_BASE || probe[0] != 0
        || sys_munmap(probe, USER_PAGE_SIZE) != NEVA_STATUS_OK
        || !memory_unchanged(before)) {
        fail("mmap metadata recovery");
    }

    test_lazy_fault_failure(VM_FAILURE_METADATA, 1,
                            TEST_BASE + 0x00400000ULL,
                            "fault metadata rollback");
    test_lazy_fault_failure(VM_FAILURE_DATA_PAGE, 2,
                            TEST_BASE + 0x00600000ULL,
                            "fault PMM rollback");

    uintptr_t boundary = TEST_BASE + 0x00800000ULL + TWO_MIB
        - USER_PAGE_SIZE;
    test_lazy_fault_failure(VM_FAILURE_PAGE_TABLE, 2, boundary,
                            "fault page-table rollback");
}

static void test_range_metadata_failures(void) {
    uintptr_t unmap_address = TEST_BASE + 0x00c00000ULL;
    uint8_t* mapping = fixed_map(unmap_address, 3 * USER_PAGE_SIZE);
    if ((uintptr_t)mapping != unmap_address) fail("munmap setup");
    mapping[0] = 0x11;
    mapping[USER_PAGE_SIZE] = 0x22;
    mapping[2 * USER_PAGE_SIZE] = 0x33;

    uint64_t before[4] = { 0, 0, 0, 0 };
    if (read_memory_info(before) < 0
        || arm_failure(VM_FAILURE_METADATA, 1) < 0
        || sys_munmap(mapping + USER_PAGE_SIZE, USER_PAGE_SIZE)
            != NEVA_STATUS_NO_MEMORY
        || failure_consumed() < 0 || !memory_unchanged(before)
        || mapping[0] != 0x11 || mapping[USER_PAGE_SIZE] != 0x22
        || mapping[2 * USER_PAGE_SIZE] != 0x33) {
        fail("munmap split rollback");
    }
    if (sys_munmap(mapping, 3 * USER_PAGE_SIZE) != NEVA_STATUS_OK) {
        fail("munmap recovery");
    }

    uintptr_t protect_address = TEST_BASE + 0x01000000ULL;
    mapping = fixed_map(protect_address, 3 * USER_PAGE_SIZE);
    if ((uintptr_t)mapping != protect_address) fail("mprotect setup");
    mapping[0] = 0x41;
    mapping[USER_PAGE_SIZE] = 0x42;
    mapping[2 * USER_PAGE_SIZE] = 0x43;
    if (read_memory_info(before) < 0
        || arm_failure(VM_FAILURE_METADATA, 1) < 0
        || sys_mprotect(mapping + USER_PAGE_SIZE, USER_PAGE_SIZE,
                        VM_PROT_READ) != NEVA_STATUS_NO_MEMORY
        || failure_consumed() < 0 || !memory_unchanged(before)) {
        fail("mprotect split rollback");
    }
    mapping[USER_PAGE_SIZE] = 0x52;

    if (read_memory_info(before) < 0
        || arm_failure(VM_FAILURE_METADATA, 3) < 0
        || sys_mprotect(mapping + USER_PAGE_SIZE, USER_PAGE_SIZE,
                        VM_PROT_NONE) != NEVA_STATUS_NO_MEMORY
        || failure_consumed() < 0 || !memory_unchanged(before)
        || mapping[0] != 0x41 || mapping[USER_PAGE_SIZE] != 0x52
        || mapping[2 * USER_PAGE_SIZE] != 0x43) {
        fail("mprotect retained rollback");
    }
    mapping[USER_PAGE_SIZE] = 0x62;
    if (sys_mprotect(mapping + USER_PAGE_SIZE, USER_PAGE_SIZE,
                     VM_PROT_NONE) != NEVA_STATUS_OK
        || sys_mprotect(mapping + USER_PAGE_SIZE, USER_PAGE_SIZE,
                        VM_PROT_READ | VM_PROT_WRITE) != NEVA_STATUS_OK
        || mapping[USER_PAGE_SIZE] != 0x62
        || sys_munmap(mapping, 3 * USER_PAGE_SIZE) != NEVA_STATUS_OK) {
        fail("mprotect recovery");
    }
}

static void test_sbrk_failures(void) {
    uint8_t* floor = (uint8_t*)sys_sbrk(0);
    uint64_t before[4] = { 0, 0, 0, 0 };
    if (floor == (uint8_t*)UINTPTR_MAX || read_memory_info(before) < 0
        || arm_failure(VM_FAILURE_METADATA, 1) < 0
        || sys_sbrk(USER_PAGE_SIZE) != (void*)UINTPTR_MAX
        || failure_consumed() < 0 || sys_sbrk(0) != floor
        || !memory_unchanged(before)) {
        fail("sbrk metadata rollback");
    }
    uint8_t* growth = (uint8_t*)sys_sbrk(2 * USER_PAGE_SIZE);
    if (growth != floor || growth[0] != 0 || growth[USER_PAGE_SIZE] != 0) {
        fail("sbrk recovery growth");
    }
    growth[0] = 0x71;
    growth[USER_PAGE_SIZE] = 0x72;
    if (sys_sbrk(-(intptr_t)(2 * USER_PAGE_SIZE))
            != floor + 2 * USER_PAGE_SIZE
        || sys_sbrk(0) != floor || !memory_unchanged(before)) {
        fail("sbrk recovery shrink");
    }
}

static void test_shm_failures(void) {
    uint64_t before_create[4] = { 0, 0, 0, 0 };
    if (read_memory_info(before_create) < 0
        || arm_failure(VM_FAILURE_DATA_PAGE, 2) < 0) {
        fail("SHM create setup");
    }
    uint32_t failed = sys_shm_create(2 * USER_PAGE_SIZE);
    if ((failed != NEVA_INVALID_HANDLE && failed != UINT32_MAX)
        || failure_consumed() < 0 || !memory_unchanged(before_create)) {
        fail("SHM create PMM rollback");
    }

    uint32_t handle = sys_shm_create(USER_PAGE_SIZE);
    uint64_t before_map[4] = { 0, 0, 0, 0 };
    if (handle == NEVA_INVALID_HANDLE || handle == UINT32_MAX
        || read_memory_info(before_map) < 0
        || arm_failure(VM_FAILURE_METADATA, 1) < 0
        || sys_shm_map(handle) != NULL
        || failure_consumed() < 0 || !memory_unchanged(before_map)) {
        fail("SHM metadata rollback");
    }
    if (arm_failure(VM_FAILURE_PAGE_TABLE, 1) < 0
        || sys_shm_map(handle) != NULL
        || failure_consumed() < 0 || !memory_unchanged(before_map)) {
        fail("SHM page-table rollback");
    }
    uint8_t* mapping = (uint8_t*)sys_shm_map(handle);
    if ((uintptr_t)mapping != USER_SHM_BASE) fail("SHM recovery map");
    mapping[0] = 0x81;
    if (sys_shm_unmap(handle) != 0 || !memory_unchanged(before_create)) {
        fail("SHM recovery cleanup");
    }
}

static void test_cow_failures(void) {
    uintptr_t address = TEST_BASE + 0x01400000ULL;
    uint64_t initial[4] = { 0, 0, 0, 0 };
    if (read_memory_info(initial) < 0) fail("COW baseline");
    uint8_t* mapping = fixed_map(address, 4 * USER_PAGE_SIZE);
    if ((uintptr_t)mapping != address) fail("COW setup");
    for (size_t page = 0; page < 4; page++) {
        mapping[page * USER_PAGE_SIZE] = (uint8_t)(0x90U + page);
    }

    uint64_t before[4] = { 0, 0, 0, 0 };
    uint64_t parent_state = page_state(address);
    const uint32_t fork_failures[] = {
        VM_FAILURE_METADATA,
        VM_FAILURE_PAGE_TABLE,
        VM_FAILURE_FRAME_REFERENCE,
    };
    const uint32_t fail_matches[] = { 1U, 1U, 2U };
    if (read_memory_info(before) < 0 || parent_state == 0) {
        fail("fork rollback baseline");
    }
    for (size_t i = 0; i < sizeof(fork_failures) / sizeof(fork_failures[0]);
         i++) {
        if (arm_failure(fork_failures[i], fail_matches[i]) < 0
            || sys_fork() != -1 || failure_consumed() < 0
            || !memory_unchanged(before) || page_state(address) != parent_state) {
            fail("fork preparation rollback");
        }
    }
    for (size_t page = 0; page < 4; page++) {
        uint8_t expected = (uint8_t)(0x90U + page);
        if (mapping[page * USER_PAGE_SIZE] != expected) {
            fail("fork parent PTE rollback");
        }
        mapping[page * USER_PAGE_SIZE] = (uint8_t)(expected + 0x10U);
    }

    int64_t child = sys_fork();
    if (child == 0) {
        g_sigbus_count = 0;
        if (arm_failure(VM_FAILURE_DATA_PAGE, 1) < 0) sys_exit(6);
        mapping[0] = 0xE0U;
        if (g_sigbus_count != 1 || failure_consumed() < 0
            || mapping[0] != 0xA0U) {
            sys_exit(6);
        }
        mapping[0] = 0xE1U;
        sys_exit(mapping[0] == 0xE1U ? 0 : 6);
    }
    if (child < 0 || sys_wait((uint32_t)child) != 0
        || mapping[0] != 0xA0U
        || sys_munmap(mapping, 4 * USER_PAGE_SIZE) != NEVA_STATUS_OK
        || !memory_unchanged(initial)) {
        fail("COW allocation rollback");
    }
}

static void test_exec_failures(void) {
    uint32_t snapshot_rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC
        | HANDLE_RIGHT_EXECUTE | HANDLE_RIGHT_EXECUTE_MAP;
    uint32_t flagged = sys_handle_dup(g_executable, snapshot_rights);
    uint32_t retained = sys_handle_dup(g_executable, snapshot_rights);
    if (flagged == NEVA_INVALID_HANDLE
        || flagged == UINT32_MAX || retained == NEVA_INVALID_HANDLE
        || retained == UINT32_MAX
        || sys_handle_set_flags(flagged, HANDLE_FLAG_CLOEXEC)
            != NEVA_STATUS_OK) {
        fail("exec failure setup");
    }

    const uint32_t failure_kinds[] = {
        VM_FAILURE_PAGE_TABLE,
        VM_FAILURE_METADATA,
    };
    uint64_t exec_baseline[4] = { 0, 0, 0, 0 };
    if (read_memory_info(exec_baseline) < 0) fail("exec baseline");
    for (size_t i = 0; i < sizeof(failure_kinds) / sizeof(failure_kinds[0]);
         i++) {
        uint32_t executable = g_executable;
        int armed = executable && executable != UINT32_MAX
            ? arm_failure(failure_kinds[i], 1) : -1;
        int exec_status = armed == 0
            ? sys_exec_handle(executable, NULL, 0) : 0;
        int consumed = failure_consumed();
        int flagged_flags = sys_handle_get_flags(flagged);
        int retained_flags = sys_handle_get_flags(retained);
        uint64_t flagged_size = sys_rpc(flagged, FILE_RPC_SIZE, 0, 0);
        uint64_t retained_size = sys_rpc(retained, FILE_RPC_SIZE, 0, 0);
        if (!executable || executable == UINT32_MAX || armed < 0
            || exec_status != -1 || consumed < 0
            || flagged_flags != HANDLE_FLAG_CLOEXEC || retained_flags != 0
            || flagged_size == (uint64_t)-1
            || retained_size == (uint64_t)-1) {
            neva_print("VM_EXEC_DIAG kind=");
            neva_print_int(failure_kinds[i]);
            neva_print(" executable=");
            neva_print_int(executable);
            neva_print(" armed=");
            neva_print_int((uint64_t)(int64_t)armed);
            neva_print(" exec=");
            neva_print_int((uint64_t)(int64_t)exec_status);
            neva_print(" consumed=");
            neva_print_int((uint64_t)(int64_t)consumed);
            neva_print(" flags=");
            neva_print_int((uint64_t)(int64_t)flagged_flags);
            neva_putc('/');
            neva_print_int((uint64_t)(int64_t)retained_flags);
            neva_print(" sizes=");
            neva_print_int(flagged_size);
            neva_putc('/');
            neva_print_int(retained_size);
            neva_putc('\n');
            fail("exec preparation preserves handles");
        }
        if (!memory_unchanged(exec_baseline)) {
            neva_print("VM_EXEC_LEAK_KIND: ");
            neva_print_int(failure_kinds[i]);
            neva_putc('\n');
            fail("exec failure accounting");
        }
    }

    neva_println("B6_EXEC_CAPABILITY: rollback PASS");

    // Capability release is the lifecycle boundary. FILE_RPC_CLOSE is a
    // compatibility method and is not uniformly implemented by every file
    // object behind the bootstrap mount view.
    if (sys_handle_close(flagged) != 0 || sys_handle_close(retained) != 0) {
        fail("exec failure cleanup");
    }
}

static void warm_allocator(void) {
    uint8_t* mapping = fixed_map(TEST_BASE, USER_PAGE_SIZE);
    if ((uintptr_t)mapping != TEST_BASE
        || sys_munmap(mapping, USER_PAGE_SIZE) != NEVA_STATUS_OK) {
        sys_exit(1);
    }
    uint32_t handle = sys_shm_create(USER_PAGE_SIZE);
    void* shared = sys_shm_map(handle);
    if (handle == NEVA_INVALID_HANDLE || !shared
        || sys_shm_unmap(handle) != 0) {
        sys_exit(1);
    }
    sys_exit(0);
}

static void test_capability_exec_success(void) {
    int64_t child = sys_fork();
    if (child == 0) {
        static const char arguments[] = "test_vm_failures exec-helper";
        if (sys_handle_set_flags(g_executable, HANDLE_FLAG_CLOEXEC)
                != NEVA_STATUS_OK
            || sys_exec_handle(
                   g_executable, arguments, sizeof(arguments) - 1U) == -1) {
            sys_exit(2);
        }
        sys_exit(2);
    }
    if (child < 0 || sys_wait((uint32_t)child) != 0) {
        fail("capability exec commit");
    }
}

static void test_capability_exec_validation(void) {
    uint32_t attenuated = sys_handle_dup(
        g_executable, HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC);
    int zero = sys_exec_handle(0, NULL, 0);
    int wide = sys_exec_handle(UINT32_MAX, NULL, 0);
    int family = sys_exec_handle(g_system, NULL, 0);
    int rights = sys_exec_handle(attenuated, NULL, 0);
    int argv = sys_exec_handle(
        g_executable, (const char*)0x30000000ULL, 1);
    if (!attenuated || attenuated == UINT32_MAX
        || zero != -1 || wide != -1 || family != -1 || rights != -1
        || argv != -1 || sys_handle_close(attenuated) != 0) {
        fail("capability exec validation");
    }
    neva_println("B6_EXEC_CAPABILITY: validation PASS");
}

static void run_failure_matrix(void) {
    // Materialize this writable-image page before any exact PMM baselines. The
    // failure matrix itself is a fork child, so its first write is a COW fault.
    g_sigbus_count = 0;
    uint64_t baseline[4] = { 0, 0, 0, 0 };
    if (read_memory_info(baseline) < 0) fail("live baseline");
    sys_sigaction(SIGBUS, sigbus_handler);
    test_mmap_failures();
    test_range_metadata_failures();
    test_sbrk_failures();
    test_shm_failures();
    test_cow_failures();
    test_exec_failures();
    if (!memory_unchanged(baseline)) fail("live final accounting");
    sys_exit(0);
}

void main(int argc, char* argv[]) {
    if (argc == 2 && strcmp(argv[1], "exec-helper") == 0) {
        neva_println("B6_EXEC_CAPABILITY: commit PASS");
        sys_exit(0);
    }
    NevaStartupHandleV1 system;
    NevaStartupHandleV1 executable;
    if (neva_startup_find("system", &system) != NEVA_STATUS_OK
        || neva_startup_find("exec", &executable) != NEVA_STATUS_OK) {
        sys_exit(1);
    }
    g_system = system.handle;
    g_executable = executable.handle;
    // The service is shipped so the special test kernel can execute it through
    // the capability-native boot path. Production kernels keep it inert.
    if ((int64_t)sys_rpc(
            g_system, SYSTEM_RPC_VM_FAILURE_STATE, 0, 0) < 0) {
        sys_exit(0);
    }
    test_capability_exec_validation();
    test_capability_exec_success();
    int64_t warmup = sys_fork();
    if (warmup == 0) warm_allocator();
    if (warmup < 0 || sys_wait((uint32_t)warmup) != 0) fail("warmup");

    int64_t fork_barrier_result = sys_event_create(0, 1);
    if (fork_barrier_result <= 0 || fork_barrier_result > UINT32_MAX) {
        fail("fork barrier");
    }
    uint32_t fork_barrier = (uint32_t)fork_barrier_result;
    uint64_t baseline[4] = { 0, 0, 0, 0 };
    if (read_memory_info(baseline) < 0) fail("baseline");
    int64_t child = sys_fork();
    if (child == 0) {
        if (sys_event_wait(fork_barrier, NEVA_DEADLINE_INFINITE, 0)
                != NEVA_STATUS_OK) {
            fail("fork barrier wait");
        }
        run_failure_matrix();
    }
    if (child > 0
        && sys_event_signal(fork_barrier, 1) != NEVA_STATUS_OK) {
        fail("fork barrier signal");
    }
    if (child < 0 || sys_wait((uint32_t)child) != 0) fail("child");
    if (!memory_unchanged(baseline)) fail("exit accounting");
    if (sys_handle_close(fork_barrier) != 0) fail("fork barrier cleanup");

    neva_println("VM_FAILURE_TEST: PASS");
    sys_exit(0);
}
