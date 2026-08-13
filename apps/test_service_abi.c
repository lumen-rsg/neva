#include "libneva.h"

static int64_t invoke_service_syscall(uint64_t number, uint64_t argument1,
                                      uint64_t deadline) {
    register uint64_t x0 __asm__("x0") = 0;
    register uint64_t x1 __asm__("x1") = argument1;
    register uint64_t x2 __asm__("x2") = 0;
    register uint64_t x3 __asm__("x3") = 0;
    register uint64_t x4 __asm__("x4") = 0;
    register uint64_t x5 __asm__("x5") = 0;
    register uint64_t x6 __asm__("x6") = deadline;
    register uint64_t x7 __asm__("x7") = 1;
    register uint64_t x8 __asm__("x8") = number;
    __asm__ volatile("svc #0"
                     : "+r"(x0)
                     : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5),
                       "r"(x6), "r"(x7), "r"(x8)
                     : "memory");
    return (int64_t)x0;
}

void main(void) {
    if (invoke_service_syscall(SYS_SERVICE_CALL, 1, NEVA_DEADLINE_INFINITE)
               != NEVA_STATUS_BAD_HANDLE
        || invoke_service_syscall(SYS_SERVICE_RECV, NEVA_DEADLINE_INFINITE, 0)
               != NEVA_STATUS_BAD_HANDLE
        || invoke_service_syscall(SYS_SERVICE_REPLY, 1, 0)
               != NEVA_STATUS_BAD_HANDLE
        || invoke_service_syscall(SYS_SERVICE_ASYNC_CALL, 1,
                                  NEVA_DEADLINE_INFINITE)
               != NEVA_STATUS_BAD_HANDLE
        || invoke_service_syscall(SYS_SERVICE_CALL_PAIR, 1,
                                  NEVA_DEADLINE_INFINITE)
               != NEVA_STATUS_BAD_HANDLE
        || invoke_service_syscall(SYS_SERVICE_ASYNC_PAIR, 1,
                                  NEVA_DEADLINE_INFINITE)
               != NEVA_STATUS_BAD_HANDLE) {
        neva_println("SERVICE_RUNTIME_TEST: FAIL typed handles");
        sys_exit(1);
    }
    // Slot four is outside the per-process async ceiling and must fail without
    // blocking even with an infinite deadline.
    register uint64_t x0 __asm__("x0") = NEVA_SERVICE_CALLS_PER_PROCESS_MAX;
    register uint64_t x1 __asm__("x1") = NEVA_DEADLINE_INFINITE;
    register uint64_t x8 __asm__("x8") = SYS_SERVICE_WAIT;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x8) : "memory");
    if ((int64_t)x0 != NEVA_STATUS_INVALID_ARGUMENT) {
        neva_println("SERVICE_RUNTIME_TEST: FAIL wait bound");
        sys_exit(1);
    }
    neva_println("SERVICE_RUNTIME_TEST: PASS");
    sys_exit(0);
}
