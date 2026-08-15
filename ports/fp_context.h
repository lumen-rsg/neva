#pragma once

#include <stdint.h>

#define NEVA_FP_REGISTER_WORDS 64

// Complete per-thread Armv8-A FP/Advanced SIMD state. The register bank is
// explicitly 16-byte aligned for paired Q-register loads and stores.
typedef struct {
    _Alignas(16) uint64_t registers[NEVA_FP_REGISTER_WORDS];
    uint32_t fpsr;
    uint32_t fpcr;
} NevaFpState;

_Static_assert(_Alignof(NevaFpState) == 16,
               "NevaFpState must remain Q-register aligned");

void fp_context_save(NevaFpState* state);
void fp_context_restore(const NevaFpState* state);
