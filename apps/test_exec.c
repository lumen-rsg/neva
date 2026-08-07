//
// test_exec — Verify exec() replaces the current process image.
// Calls exec("ps") — if successful, ps output appears instead of the FAIL message.
//
#include "libneva.h"

void main(void) {
    uint32_t pid_before = sys_getpid();
    neva_print("EXEC_TEST: pid=");
    neva_print_int(pid_before);
    neva_print(" (before exec)\n");

    int ret = sys_exec("ps", NULL, 0);

    // If we reach here, exec failed
    neva_print("EXEC_TEST: FAIL (exec returned ");
    neva_print_int((uint64_t)ret);
    neva_print(")\n");
    sys_exit(0);
}
