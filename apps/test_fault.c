//
// test_fault — Verifies exception handling kills the faulting process
//
// Deliberately dereferences NULL. The kernel should:
//   1. Catch the data abort
//   2. Print diagnostic output (ESR, ELR)
//   3. Kill this process
//   4. Return to the shell
//

#include "libneva.h"

void main(void) {
    neva_println("About to fault...");
    volatile int* p = (int*)0;
    *p = 42;  // NULL dereference -> data abort -> process killed
    neva_println("SHOULD NOT REACH HERE");
    sys_exit(0);
}
