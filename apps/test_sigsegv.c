//
// test_sigsegv — Verifies SIGSEGV delivery and recovery from fault
//
// 1. Install a SIGSEGV handler
// 2. Dereference NULL to trigger data abort
// 3. Kernel delivers SIGSEGV instead of killing
// 4. Handler sets recovery flag
// 5. After sigreturn, main continues
//

#include "libneva.h"

static volatile int recovered = 0;

void sigsegv_handler(int sig) {
    (void)sig;
    recovered = 1;
}

void main(void) {
    sys_sigaction(SIGSEGV, sigsegv_handler);
    neva_println("SIGSEGV handler installed, about to fault...");

    // Use one explicit faulting instruction. A C null dereference is undefined
    // behavior, so an optimizing compiler may place a BRK after the store and
    // turn recovery into a second-fault loop.
    uintptr_t fault_address = 0;
    __asm__ volatile("str wzr, [%0]" : : "r"(fault_address) : "memory");

    // After sigreturn from handler, we land here
    if (recovered) {
        neva_println("SIGSEGV_TEST: PASS (recovered from fault)");
    } else {
        neva_println("SIGSEGV_TEST: FAIL (did not recover)");
    }

    sys_exit(0);
}
