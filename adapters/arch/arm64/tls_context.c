//
// Arm64 per-thread TLS base (TPIDR_EL0) context switching.
//

#include "tls_context.h"

void tls_context_save(uint64_t* tls_base) {
    uint64_t value;
    __asm__ volatile(
        "mrs %0, tpidr_el0\n"
        : "=r"(value)
        :
        : "memory"
    );
    *tls_base = value;
}

void tls_context_restore(uint64_t tls_base) {
    __asm__ volatile(
        "msr tpidr_el0, %0\n"
        :
        : "r"(tls_base)
        : "memory"
    );
}
