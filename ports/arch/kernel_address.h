#pragma once

#if defined(__aarch64__) || defined(NEVA_ARCH_ARM64) || defined(NEVA_HOST_TEST)
#include "arm64/kernel_address.h"
#elif defined(__mips__) || defined(NEVA_ARCH_MIPS32)
#include "mips32/kernel_address.h"
#elif defined(__arm__)
#error "armhf kernel address layout not implemented yet"
#elif defined(__x86_64__)
#error "x64 kernel address layout not implemented yet"
#elif defined(__riscv)
#error "riscv kernel address layout not implemented yet"
#else
#error "Unsupported target architecture for kernel address layout"
#endif
