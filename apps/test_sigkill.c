//
// test_sigkill — Verifies SIGKILL cannot be caught
//
// sys_sigaction(SIGKILL, handler) should return -1.
//

#include "libneva.h"

void dummy_handler(int sig) {
    (void)sig;
}

void main(void) {
    sighandler_t ret = sys_sigaction(SIGKILL, dummy_handler);

    if (ret == (sighandler_t)(uint64_t)-1) {
        neva_println("SIGKILL_TEST: PASS (cannot set handler)");
    } else {
        neva_println("SIGKILL_TEST: FAIL (handler was accepted)");
    }

    sys_exit(0);
}
