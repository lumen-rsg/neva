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

static __attribute__((no_stack_protector)) uintptr_t stack_protector_draw_guard(void) {
    // Clear byte 0 (NUL) to act as a C-string terminator against string overreads
    // while keeping full CSPRNG entropy in all upper bytes.
    uint64_t raw = prng_next();
    uintptr_t guard = (uintptr_t)(raw & ~(uint64_t)0xFFULL);
    if (guard == 0) {
        guard = (uintptr_t)(0x5A3C96E1B472D800ULL & ~(uint64_t)0xFFULL);
    }
    return guard;
}

__attribute__((used, no_stack_protector)) void stack_protector_init_boot(void) {
    uint64_t t0 = arch_counter_read();
    uint64_t seed = t0 ^ 0x9E3779B97F4A7C15ULL;
    if (seed == 0) seed = 0xD1B54A32D192ED03ULL;
    prng_seed(seed);

    uint64_t early_entropy[8];
    early_entropy[0] = t0;
    early_entropy[1] = arch_virtual_counter_read();
    early_entropy[2] = arch_counter_frequency();
    early_entropy[3] = arch_cpu_read_id();
    early_entropy[4] = arch_cpu_affinity_id();
    early_entropy[5] = (uint64_t)arch_read_stack_pointer();
    early_entropy[6] = (uint64_t)(uintptr_t)&__stack_chk_guard;
    early_entropy[7] = arch_counter_read();
    prng_mix_entropy((const uint8_t*)early_entropy, sizeof(early_entropy));

    __stack_chk_guard = stack_protector_draw_guard();
    arch_memory_barrier_store();
}

// Re-key the stack canary after hardware RNG initialization. Must ONLY be
// called from a no_stack_protector entry point (kmain) before secondary CPUs
// start, when zero active caller frames hold a saved copy of the old canary.
__attribute__((used, noinline, no_stack_protector))
void stack_protector_reseed(void) {
    uint64_t sample[2];
    sample[0] = arch_counter_read();
    sample[1] = arch_virtual_counter_read();
    prng_mix_entropy((const uint8_t*)sample, sizeof(sample));
    __stack_chk_guard = stack_protector_draw_guard();
    arch_memory_barrier_store();
}

[[noreturn]] __attribute__((used, no_stack_protector)) void __stack_chk_fail(void) {
    panic_now("stack-smashing");
}
