#include "libneva.h"

static int64_t invoke_reserved_service_syscall(uint64_t number) {
    register uint64_t x0 __asm__("x0") = 0;
    register uint64_t x1 __asm__("x1") = 0;
    register uint64_t x2 __asm__("x2") = 0;
    register uint64_t x3 __asm__("x3") = 0;
    register uint64_t x4 __asm__("x4") = 0;
    register uint64_t x5 __asm__("x5") = 0;
    register uint64_t x6 __asm__("x6") = 0;
    register uint64_t x8 __asm__("x8") = number;
    __asm__ volatile("svc #0"
                     : "+r"(x0)
                     : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5),
                       "r"(x6), "r"(x8)
                     : "memory");
    return (int64_t)x0;
}

void main(void) {
    for (uint64_t number = SYS_SERVICE_CALL; number <= SYS_SERVICE_WAIT;
         number++) {
        if (invoke_reserved_service_syscall(number)
            != NEVA_STATUS_NOT_SUPPORTED) {
            neva_println("SERVICE_ABI_TEST: FAIL partial syscall exposure");
            sys_exit(1);
        }
    }
    neva_println("SERVICE_ABI_TEST: PASS");
    sys_exit(0);
}
