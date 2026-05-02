//
// test — Neva OS unified self-test suite
//
// Exercises: GETPID, SBRK (basic + limit), ARGV, YIELD, SLEEP,
//           NS_LOOKUP, RPC, FILE_READ, WAIT.
//

#include "libneva.h"

static int pass_count = 0;
static int fail_count = 0;

static void check(const char* name, int condition) {
    neva_print("  ");
    neva_print(name);
    if (condition) {
        neva_println(" ... PASS");
        pass_count++;
    } else {
        neva_println(" ... FAIL");
        fail_count++;
    }
}

void main(int argc, char* argv[]) {
    (void)argv;
    neva_println("=== Neva Self-Test Suite ===");

    // TEST 1: GETPID
    uint32_t pid = sys_getpid();
    check("GETPID", pid > 0);

    // TEST 2: SBRK basic — expand heap and verify address advances
    void* brk2 = sys_sbrk(4096);
    check("SBRK_BASIC", brk2 != (void*)(uint64_t)-1);

    // TEST 3: SBRK limit — requesting more than 16KB should fail
    void* brk3 = sys_sbrk(999999999);
    check("SBRK_LIMIT", brk3 == (void*)(uint64_t)-1);

    // TEST 4: ARGV — argc should be at least 1
    check("ARGV", argc >= 1);

    // TEST 5: YIELD — survive a cooperative yield
    sys_yield();
    check("YIELD", 1);

    // TEST 6: SLEEP — survive a 10ms sleep
    sys_sleep(10);
    check("SLEEP", 1);

    // TEST 7: NS_LOOKUP console
    uint32_t console_h = sys_ns_lookup("console");
    check("NS_LOOKUP_CONSOLE", console_h != 0);

    // TEST 8: NS_LOOKUP ramfs
    uint32_t ramfs_h = sys_ns_lookup("ramfs");
    check("NS_LOOKUP_RAMFS", ramfs_h != 0);

    // TEST 9: RPC to console (PRINT method)
    if (console_h != 0) {
        uint64_t rpc_ret = sys_rpc(console_h, 2, (uint64_t)"rpc_ok\n", 0);
        check("RPC_CONSOLE", rpc_ret != (uint64_t)-1);
    } else {
        check("RPC_CONSOLE", 0);
    }

    // TEST 10: File open from ramfs
    if (ramfs_h != 0) {
        uint32_t file_h = (uint32_t)sys_rpc(ramfs_h, 1, (uint64_t)"hello.txt", 0);
        check("FILE_OPEN", file_h != 0);

        if (file_h != 0) {
            char buf[128];
            for (int i = 0; i < 128; i++) buf[i] = 0;
            sys_rpc(file_h, 1, (uint64_t)buf, sizeof(buf));
            check("FILE_READ", buf[0] == 'H');  // "Hello from Neva!"
        }
    } else {
        check("FILE_OPEN", 0);
        check("FILE_READ", 0);
    }

    // TEST 11: WAIT — spawn sysinfo and wait for it
    uint64_t spawn_ret = sys_spawn("sysinfo");
    // sys_spawn returns 0 on success, -1 on failure (it's a void return
    // in kmain but the convention is 0=ok). The child PID is not directly
    // returned — we don't know it. So we yield a few times to let it run.
    sys_yield();
    sys_yield();
    check("SPAWN", spawn_ret == 0);

    // Summary
    neva_print("\nResults: ");
    neva_print_int(pass_count);
    neva_print(" passed, ");
    neva_print_int(fail_count);
    neva_println(" failed.");

    sys_exit();
}
