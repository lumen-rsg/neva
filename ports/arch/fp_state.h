#pragma once

#if defined(__aarch64__) || defined(NEVA_ARCH_ARM64) || defined(NEVA_HOST_TEST)
#include "arm64/fp_state.h"
#elif defined(__mips__) || defined(NEVA_ARCH_MIPS32)
#include "mips32/fp_state.h"
#elif defined(__arm__)
#error "armhf NevaFpState port not implemented yet"
#elif defined(__x86_64__)
#error "x64 NevaFpState port not implemented yet"
#elif defined(__riscv)
#error "riscv NevaFpState port not implemented yet"
#else
#error "Unsupported target architecture for NevaFpState"
#endif
