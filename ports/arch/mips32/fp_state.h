#pragma once
#include <stdint.h>

typedef struct {
    _Alignas(16) uint64_t registers[32];
    uint32_t fcsr;
    uint32_t fir;
} NevaFpState;

_Static_assert(_Alignof(NevaFpState) == 16,
               "NevaFpState must remain 16-byte aligned");
