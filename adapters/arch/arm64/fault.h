#pragma once

#include "signal.h"
#include <stdint.h>

// Called only for an unresolved synchronous EL0 exception, never SVC or EL1.
static inline int arm64_fault_signal(uint64_t esr) {
    uint32_t exception_class = (uint32_t)(esr >> 26) & 0x3fU;
    if (exception_class == 0x00U || exception_class == 0x18U) return SIGILL;
    if (exception_class == 0x22U || exception_class == 0x26U) return SIGBUS;
    if (exception_class == 0x20U || exception_class == 0x24U) {
        uint32_t status = (uint32_t)esr & 0x3fU;
        // Alignment, synchronous external abort, and parity/ECC failures.
        if (status == 0x21U || status == 0x10U || status == 0x18U
            || (status >= 0x14U && status <= 0x17U)
            || (status >= 0x1cU && status <= 0x1fU)) return SIGBUS;
    }
    // Preserve the existing fail-closed classification for other exceptions.
    // Debug and floating-point trap personalities are not qualified here.
    return SIGSEGV;
}
