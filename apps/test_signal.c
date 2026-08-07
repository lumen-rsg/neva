//
// test_signal — Verifies SIGUSR1 signal delivery via self-signal
//
// 1. Install a SIGUSR1 handler
// 2. Self-signal via sys_kill(getpid(), SIGUSR1)
// 3. Handler runs and sets a flag
// 4. After sigreturn, verify the flag
//

#include "libneva.h"

static volatile int sigusr1_received = 0;

void sigusr1_handler(int sig) {
    sigusr1_received = sig;
}

void main(void) {
    // Install handler
    sighandler_t old = sys_sigaction(SIGUSR1, sigusr1_handler);
    neva_print("SIGACTION: old handler = ");
    neva_print_int((uint64_t)(uintptr_t)old);
    neva_println("");

    // Self-signal
    uint32_t my_pid = sys_getpid();
    int ret = sys_kill(my_pid, SIGUSR1);
    neva_print("KILL returned: ");
    neva_print_int((uint64_t)ret);
    neva_println("");

    // After sigreturn, we continue here
    neva_print("Signal received: ");
    neva_print_int(sigusr1_received);
    neva_println("");

    if (sigusr1_received == SIGUSR1) {
        neva_println("SIGNAL_TEST: PASS");
    } else {
        neva_println("SIGNAL_TEST: FAIL");
    }

    sys_exit(0);
}
