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

int fault_access_copy(void* destination, const void* source, size_t size) {
    if (size == 0) return 0;
    CpuLocal* cpu = cpulocal_get();
    if (!cpu || !destination || !source) return -1;

    volatile uintptr_t* slot = &cpu->user_access_fixup;
    uintptr_t fixup;
    uint64_t saved_daif;
    uintptr_t d = (uintptr_t)destination;
    uintptr_t s = (uintptr_t)source;
    size_t rem = size;
    uint64_t tmp0;
    uint64_t tmp1;
    int result;

    __asm__ volatile(
        "mrs %[saved_daif], daif\n"
        "msr daifset, #3\n"
        "adr %[fixup], 5f\n"
        "str %[fixup], [%[slot]]\n"
        "eor %[tmp0], %[d], %[s]\n"
        "tst %[tmp0], #7\n"
        "b.ne 3f\n"
        "0:\n"
        "cbz %[rem], 4f\n"
        "tst %[d], #7\n"
        "b.eq 1f\n"
        "ldrb %w[tmp0], [%[s]], #1\n"
        "strb %w[tmp0], [%[d]], #1\n"
        "sub %[rem], %[rem], #1\n"
        "b 0b\n"
        "1:\n"
        "cmp %[rem], #16\n"
        "b.lo 2f\n"
        "ldp %[tmp0], %[tmp1], [%[s]], #16\n"
        "stp %[tmp0], %[tmp1], [%[d]], #16\n"
        "sub %[rem], %[rem], #16\n"
        "b 1b\n"
        "2:\n"
        "cmp %[rem], #8\n"
        "b.lo 3f\n"
        "ldr %[tmp0], [%[s]], #8\n"
        "str %[tmp0], [%[d]], #8\n"
        "sub %[rem], %[rem], #8\n"
        "3:\n"
        "cbz %[rem], 4f\n"
        "ldrb %w[tmp0], [%[s]], #1\n"
        "strb %w[tmp0], [%[d]], #1\n"
        "sub %[rem], %[rem], #1\n"
        "b 3b\n"
        "4:\n"
        "str xzr, [%[slot]]\n"
        "mov %w[result], wzr\n"
        "b 6f\n"
        "5:\n"
        "str xzr, [%[slot]]\n"
        "mov %w[result], #-1\n"
        "6:\n"
        "msr daif, %[saved_daif]\n"
        : [saved_daif] "=&r"(saved_daif), [fixup] "=&r"(fixup),
          [d] "+&r"(d), [s] "+&r"(s), [rem] "+&r"(rem),
          [tmp0] "=&r"(tmp0), [tmp1] "=&r"(tmp1), [result] "=&r"(result)
        : [slot] "r"(slot)
        : "cc", "memory"
    );

    return result;
}
