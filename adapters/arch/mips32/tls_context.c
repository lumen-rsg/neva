#include "tls_context.h"

void tls_context_save(uint64_t* out_tls_base) {
    if (!out_tls_base) return;
    uint32_t val;
    __asm__ volatile("mfc0 %0, $4, 2" : "=r"(val));
    *out_tls_base = (uint64_t)val;
}

void tls_context_restore(uint64_t tls_base) {
    uint32_t val = (uint32_t)tls_base;
    __asm__ volatile(
        "mtc0 %0, $4, 2\n"
        "sll $zero, $zero, 1\n"
        "sll $zero, $zero, 1\n"
        "sll $zero, $zero, 1\n"
        "sll $zero, $zero, 1\n"
        :: "r"(val) : "memory");
}
