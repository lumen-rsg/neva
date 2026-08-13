//
// test_exec — Verify exec() rolls back failures and replaces on success.
//
#include "libneva.h"

static int read_memory_info(uint64_t info[4]) {
    return sys_rpc(3, SYSTEM_RPC_MEM_INFO, (uint64_t)(uintptr_t)info,
                   4 * sizeof(uint64_t)) == 4 ? 0 : -1;
}

static void fail(const char* reason) {
    neva_print("EXEC_TRANSACTION_TEST: FAIL (");
    neva_print(reason);
    neva_println(")");
    sys_exit(1);
}

static size_t append_uint(char* buffer, size_t offset, uint32_t value) {
    char digits[10];
    size_t count = 0;
    do {
        digits[count++] = (char)('0' + value % 10U);
        value /= 10U;
    } while (value != 0);
    while (count > 0) buffer[offset++] = digits[--count];
    return offset;
}

static uint32_t open_executable(uint32_t vfs, const char* path) {
    uint64_t result = sys_rpc(
        vfs, VFS_RPC_OPEN_EXEC, (uint64_t)(uintptr_t)path, 0);
    return result > 0 && result <= UINT32_MAX ? (uint32_t)result : 0;
}

void main(void) {
    uint32_t pid_before = sys_getpid();
    uint64_t before[4];
    uint64_t after[4];

    uint32_t vfs = neva_catalog_lookup("vfs");
    if (vfs == 0) fail("VFS lookup");
    if (read_memory_info(before) < 0) fail("meminfo before");

    uint32_t readable = (uint32_t)sys_rpc(
        vfs, VFS_RPC_OPEN, (uint64_t)(uintptr_t)"/bin/noexec-test", 0);
    if (readable == 0 || readable == (uint32_t)-1) {
        fail("non-executable fixture is not readable");
    }
    if (sys_rpc(vfs, VFS_RPC_OPEN_EXEC,
                (uint64_t)(uintptr_t)"/bin/noexec-test", 0) != (uint64_t)-1) {
        fail("executable-open bypassed mode");
    }

    if (sys_spawn("/bin/noexec-test") != (uint64_t)-1) {
        fail("non-executable spawn unexpectedly succeeded");
    }
    if (sys_exec_handle(readable, NULL, 0) != -1) {
        fail("read-only capability executed");
    }
    if (sys_handle_close(readable) < 0) fail("fixture close");
    if (sys_getpid() != pid_before) fail("PID changed after denied exec");
    neva_println("EXEC_PERMISSION_TEST: PASS");

    // The fixture has execute mode and therefore yields an execute-authorized
    // capability, but its contents are not ELF. Preparation must fail without
    // publishing its address space or disturbing this one.
    uint32_t invalid_elf = open_executable(vfs, "/bin/invalid-elf");
    if (!invalid_elf || sys_exec_handle(invalid_elf, NULL, 0) != -1) {
        fail("non-ELF exec unexpectedly succeeded");
    }
    if (sys_handle_close(invalid_elf) < 0) fail("invalid ELF close");
    if (sys_getpid() != pid_before) fail("PID changed after failed exec");
    if (read_memory_info(after) < 0) fail("meminfo after");
    if (before[0] != after[0] || before[2] != after[2]) {
        fail("failed exec leaked resources");
    }

    neva_println("EXEC_TRANSACTION_TEST: ROLLBACK PASS");

    uint32_t flagged = (uint32_t)sys_rpc(
        vfs, VFS_RPC_OPEN, (uint64_t)(uintptr_t)"/etc/passwd", 0);
    uint32_t retained = (uint32_t)sys_rpc(
        vfs, VFS_RPC_OPEN, (uint64_t)(uintptr_t)"/etc/passwd", 0);
    if (flagged == NEVA_INVALID_HANDLE || flagged == UINT32_MAX
        || retained == NEVA_INVALID_HANDLE || retained == UINT32_MAX
        || sys_handle_set_flags(flagged, HANDLE_FLAG_CLOEXEC)
            != NEVA_STATUS_OK
        || sys_handle_set_flags(retained, HANDLE_FLAGS_MASK << 1)
            != NEVA_STATUS_INVALID_ARGUMENT
        || sys_handle_get_flags(flagged) != HANDLE_FLAG_CLOEXEC
        || sys_handle_get_flags(retained) != 0) {
        fail("handle flag ABI");
    }

    invalid_elf = open_executable(vfs, "/bin/invalid-elf");
    if (!invalid_elf || sys_exec_handle(invalid_elf, NULL, 0) != -1
        || sys_handle_get_flags(flagged) != HANDLE_FLAG_CLOEXEC
        || sys_handle_get_flags(retained) != 0
        || sys_rpc(flagged, FILE_RPC_SIZE, 0, 0) == (uint64_t)-1
        || sys_rpc(retained, FILE_RPC_SIZE, 0, 0) == (uint64_t)-1) {
        fail("failed exec changed handles");
    }
    if (sys_handle_close(invalid_elf) < 0) fail("second invalid ELF close");

    int64_t child = sys_fork();
    if (child == 0) {
        sys_exit(sys_handle_get_flags(flagged) == HANDLE_FLAG_CLOEXEC
                 && sys_handle_get_flags(retained) == 0 ? 0 : 2);
    }
    if (child < 0 || sys_wait((uint32_t)child) != 0) {
        fail("fork flag inheritance");
    }

    uint32_t shm = sys_shm_create(USER_PAGE_SIZE);
    volatile uint32_t* mapping = (volatile uint32_t*)sys_shm_map(shm);
    if (shm == NEVA_INVALID_HANDLE || shm == UINT32_MAX || !mapping) {
        fail("SHM mapping setup");
    }
    *mapping = 0xC105E5U;
    if (sys_handle_close(shm) != 0 || *mapping != 0xC105E5U) {
        fail("SHM mapping lost with handle");
    }

    char arguments[64] = "test_cloexec_helper ";
    size_t length = sizeof("test_cloexec_helper ") - 1;
    length = append_uint(arguments, length, flagged);
    arguments[length++] = ' ';
    length = append_uint(arguments, length, retained);
    arguments[length] = '\0';

    uint32_t replacement = open_executable(vfs, "/bin/test_cloexec_helper");
    if (!replacement
        || sys_handle_set_flags(replacement, HANDLE_FLAG_CLOEXEC)
            != NEVA_STATUS_OK
        || sys_exec_handle(replacement, arguments, length) == -1) {
        fail("valid exec rejected");
    }

    fail("valid exec returned");
}
