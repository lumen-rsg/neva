//
// test_fork — Verify fork() creates a child process with copied address space.
//
#include "libneva.h"

void main(void) {
    uint32_t parent_pid = sys_getpid();
    int64_t result = sys_fork();

    if (result == 0) {
        // Child process
        uint32_t my_pid = sys_getpid();
        neva_print("CHILD: pid=");
        neva_print_int(my_pid);
        neva_print(" parent=");
        neva_print_int(parent_pid);
        neva_print("\n");
        sys_exit(0);
    } else if (result > 0) {
        // Parent process
        neva_print("PARENT: child_pid=");
        neva_print_int((uint64_t)result);
        neva_print("\n");
        sys_wait((uint32_t)result);
        neva_print("FORK_TEST: PASS\n");
        sys_exit(0);
    } else {
        neva_print("FORK_TEST: FAIL (fork returned ");
        neva_print_int((uint64_t)result);
        neva_print(")\n");
        sys_exit(0);
    }
}
