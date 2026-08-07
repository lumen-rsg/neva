//
// test_isolation — Verifies per-process address space isolation
//
// 1. Allocate a page via sbrk
// 2. Write a magic pattern
// 3. Spawn another process (sysinfo)
// 4. Yield to let it run
// 5. Verify magic pattern is still intact
//

#include "libneva.h"

void main(void) {
    // Allocate a page via sbrk
    char* p = (char*)sys_sbrk(4096);
    if (p == (char*)(uint64_t)-1) {
        neva_println("ISOLATION_TEST: FAIL (sbrk failed)");
        sys_exit(0);
    }

    // Write a magic pattern
    for (int i = 0; i < 16; i++) p[i] = 'A' + i;

    // Spawn another process and yield
    sys_spawn("sysinfo");
    sys_yield();
    sys_yield();
    sys_yield();

    // Check our magic is still intact
    int ok = 1;
    for (int i = 0; i < 16; i++) {
        if (p[i] != 'A' + i) { ok = 0; break; }
    }

    if (ok) {
        neva_println("ISOLATION_TEST: PASS (memory intact after spawn)");
    } else {
        neva_println("ISOLATION_TEST: FAIL (memory corrupted)");
    }

    sys_exit(0);
}
