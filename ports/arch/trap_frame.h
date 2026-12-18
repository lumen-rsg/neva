#pragma once

#if defined(__aarch64__) || defined(NEVA_ARCH_ARM64) || defined(NEVA_HOST_TEST)
#include "arm64/trap_frame.h"
#elif defined(__mips__) || defined(NEVA_ARCH_MIPS32)
#include "mips32/trap_frame.h"
#elif defined(__arm__)
#error "armhf TrapFrame port not implemented yet"
#elif defined(__x86_64__)
#error "x64 TrapFrame port not implemented yet"
#elif defined(__riscv)
#error "riscv TrapFrame port not implemented yet"
#else
#error "Unsupported target architecture for TrapFrame"
#endif
