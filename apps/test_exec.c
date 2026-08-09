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

void main(void) {
    uint32_t pid_before = sys_getpid();
    uint64_t before[4];
    uint64_t after[4];

    uint32_t vfs = sys_ns_lookup("vfs");
    if (vfs == 0) fail("VFS lookup");
    if (read_memory_info(before) < 0) fail("meminfo before");

    uint32_t readable = (uint32_t)sys_rpc(
        vfs, VFS_RPC_OPEN, (uint64_t)(uintptr_t)"/bin/noexec-test", 0);
    if (readable == 0 || readable == (uint32_t)-1) {
        fail("non-executable fixture is not readable");
    }
    if (sys_handle_close(readable) < 0) fail("fixture close");
    if (sys_rpc(vfs, VFS_RPC_OPEN_EXEC,
                (uint64_t)(uintptr_t)"/bin/noexec-test", 0) != (uint64_t)-1) {
        fail("executable-open bypassed mode");
    }

    if (sys_spawn("/bin/noexec-test") != (uint64_t)-1) {
        fail("non-executable spawn unexpectedly succeeded");
    }
    if (sys_exec("/bin/noexec-test", NULL, 0) != -1) {
        fail("non-executable exec unexpectedly succeeded");
    }
    if (sys_getpid() != pid_before) fail("PID changed after denied exec");
    neva_println("EXEC_PERMISSION_TEST: PASS");

    // /hello.c is readable from NevFS but is not an ELF image. Preparation
    // must fail without publishing its address space or disturbing this one.
    if (sys_exec("/hello.c", NULL, 0) != -1) {
        fail("non-ELF exec unexpectedly succeeded");
    }
    if (sys_getpid() != pid_before) fail("PID changed after failed exec");
    if (read_memory_info(after) < 0) fail("meminfo after");
    if (before[0] != after[0] || before[2] != after[2]) {
        fail("failed exec leaked resources");
    }

    neva_println("EXEC_TRANSACTION_TEST: ROLLBACK PASS");

    if (sys_exec("ps", NULL, 0) == -1) fail("valid exec rejected");

    fail("valid exec returned");
}
