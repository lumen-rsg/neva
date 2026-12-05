//
// ARM64 recoverable data accesses for userspace boundary copies.
//

#include "cpulocal.h"
#include "fault_access.h"

#include <stddef.h>
#include <stdint.h>

int fault_access_load_u8(const uint8_t* source, uint8_t* value) {
    CpuLocal* cpu = cpulocal_get();
    if (!cpu || !source || !value) return -1;

    volatile uintptr_t* slot = &cpu->user_access_fixup;
    uintptr_t fixup;
    uint64_t saved_daif;
    uint32_t loaded;
    int result;

    // IRQ and FIQ masking prevents a context switch while the per-CPU fixup is
    // armed. The exception handler redirects a data abort to label 1, where the
    // original interrupt mask is restored before returning an error.
    __asm__ volatile(
        "mrs %[saved_daif], daif\n"
        "msr daifset, #3\n"
        "adr %[fixup], 1f\n"
        "str %[fixup], [%[slot]]\n"
        "ldrb %w[loaded], [%[source]]\n"
        "str xzr, [%[slot]]\n"
        "mov %w[result], wzr\n"
        "b 2f\n"
        "1:\n"
        "str xzr, [%[slot]]\n"
        "mov %w[result], #-1\n"
        "2:\n"
        "msr daif, %[saved_daif]\n"
        : [saved_daif] "=&r"(saved_daif), [fixup] "=&r"(fixup),
          [loaded] "=&r"(loaded), [result] "=&r"(result)
        : [slot] "r"(slot), [source] "r"(source)
        : "memory"
    );

    if (result == 0) *value = (uint8_t)loaded;
    return result;
}

int fault_access_store_u8(uint8_t* destination, uint8_t value) {
    CpuLocal* cpu = cpulocal_get();
    if (!cpu || !destination) return -1;

    volatile uintptr_t* slot = &cpu->user_access_fixup;
    uintptr_t fixup;
    uint64_t saved_daif;
    uint32_t stored = value;
    int result;

    __asm__ volatile(
        "mrs %[saved_daif], daif\n"
        "msr daifset, #3\n"
        "adr %[fixup], 1f\n"
        "str %[fixup], [%[slot]]\n"
        "strb %w[stored], [%[destination]]\n"
        "str xzr, [%[slot]]\n"
        "mov %w[result], wzr\n"
        "b 2f\n"
        "1:\n"
        "str xzr, [%[slot]]\n"
        "mov %w[result], #-1\n"
        "2:\n"
        "msr daif, %[saved_daif]\n"
        : [saved_daif] "=&r"(saved_daif), [fixup] "=&r"(fixup),
          [result] "=&r"(result)
        : [slot] "r"(slot), [destination] "r"(destination),
          [stored] "r"(stored)
        : "memory"
    );

    return result;
}
