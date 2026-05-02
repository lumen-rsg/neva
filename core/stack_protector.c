//
// Stack canary support for Neva OS kernel.
//
// Provides __stack_chk_fail and __stack_chk_guard required by -fstack-protector-strong.
//

#include "debug.h"

const uintptr_t __stack_chk_guard = 0xDEADBEEFCAFEBABEULL;

[[noreturn]] void __stack_chk_fail(void) {
    LOG_ERROR0("STACK SMASHING DETECTED! Halting.\n");
    while (1) __asm__ volatile("wfe");
}
