//
// Stack canary support for Neva OS kernel.
//
// Provides __stack_chk_fail and __stack_chk_guard required by -fstack-protector-strong.
//

#include "panic.h"

const uintptr_t __stack_chk_guard = 0xDEADBEEFCAFEBABEULL;

[[noreturn]] __attribute__((no_stack_protector)) void __stack_chk_fail(void) {
    panic_now("stack-smashing");
}
