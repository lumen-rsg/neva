//
// Stack canary support for Neva OS kernel.
//
// Provides __stack_chk_fail and __stack_chk_guard required by -fstack-protector-strong.
//

#include "arch_cpu.h"
#include "panic.h"
#include "prng.h"

__attribute__((used, section(".data.stack_chk_guard"))) _Alignas(64)
uintptr_t __stack_chk_guard = (uintptr_t)0xDEADBEEFCAFEBABEULL;

__attribute__((used, no_stack_protector)) void stack_protector_init_boot(void) {
    uint64_t seed = arch_counter_read() ^ 0x9E3779B97F4A7C15ULL;
    if (seed == 0) seed = 0xD1B54A32D192ED03ULL;
    prng_seed(seed);
    uint64_t guard = prng_next();
    guard &= ~(uint64_t)0xFFU; // NUL terminator byte stops string overreads.
    if (guard == 0) guard = 0x5A3C96E1B472D800ULL;
    __stack_chk_guard = (uintptr_t)guard;
}

[[noreturn]] __attribute__((used, no_stack_protector)) void __stack_chk_fail(void) {
    panic_now("stack-smashing");
}
