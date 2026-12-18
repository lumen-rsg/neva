//
// apps/libc/stack_chk.c — Stack canary support (-fstack-protector-strong)
//

#include "libneva.h"

const uintptr_t __stack_chk_guard = (uintptr_t)0xDEADBEEFCAFEBABEULL;

[[noreturn]] void __stack_chk_fail(void) {
    neva_print("STACK SMASHING DETECTED!\n");
    sys_exit(1);
}
