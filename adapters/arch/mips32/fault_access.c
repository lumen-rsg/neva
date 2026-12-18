#include "cpulocal.h"
#include "fault_access.h"
#include <stddef.h>
#include <stdint.h>

extern void mips32_dcache_wbinv_all(void);

static void vipt_dcache_wbinv_all_colors(uintptr_t start, size_t size) {
    if (size == 0) return;
    if (size >= 4096U) {
        mips32_dcache_wbinv_all();
        return;
    }
    uintptr_t first = start & ~63UL;
    uintptr_t last = (start + size - 1U) & ~63UL;
    for (uintptr_t line = first; line <= last; line += 64UL) {
        uint32_t page_off = (uint32_t)(line & 0xFFFUL);
        for (uint32_t color = 0; color < 4U; color++) {
            uint32_t c_off = (color << 12) | page_off;
            for (uint32_t way = 0; way < 4U; way++) {
                uintptr_t addr = 0x80000000UL + (way << 14) + c_off;
                __asm__ volatile("cache 0x01, 0(%0)" :: "r"(addr) : "memory");
            }
        }
    }
    __asm__ volatile("sync" ::: "memory");
}

static inline uint32_t irq_save_disable(void) {
    uint32_t status;
    __asm__ volatile("mfc0 %0, $12" : "=r"(status));
    uint32_t disabled = status & ~1U;
    __asm__ volatile(
        "mtc0 %0, $12\n"
        "sll $zero, $zero, 1\n"
        "sll $zero, $zero, 1\n"
        "sll $zero, $zero, 1\n"
        "sll $zero, $zero, 1\n"
        :: "r"(disabled) : "memory");
    return status;
}

static inline void irq_restore(uint32_t status) {
    __asm__ volatile(
        "mtc0 %0, $12\n"
        "sll $zero, $zero, 1\n"
        "sll $zero, $zero, 1\n"
        "sll $zero, $zero, 1\n"
        "sll $zero, $zero, 1\n"
        :: "r"(status) : "memory");
}

int fault_access_load_u8(const uint8_t* source, uint8_t* value) {
    CpuLocal* cpu = cpulocal_get();
    if (!cpu || !source || !value) return -1;

    volatile uintptr_t* slot = &cpu->user_access_fixup;
    uint32_t saved_status = irq_save_disable();
    vipt_dcache_wbinv_all_colors((uintptr_t)source, 1U);
    uintptr_t fixup;
    uint32_t loaded = 0;
    int result;

    __asm__ volatile(
        "la %[fixup], 1f\n"
        "sw %[fixup], 0(%[slot])\n"
        "lbu %[loaded], 0(%[source])\n"
        "sync\n"
        "sll $zero, $zero, 1\n"
        "sll $zero, $zero, 1\n"
        "sll $zero, $zero, 1\n"
        "sll $zero, $zero, 1\n"
        "sw $zero, 0(%[slot])\n"
        "move %[result], $zero\n"
        "b 2f\n"
        "nop\n"
        "1:\n"
        "sw $zero, 0(%[slot])\n"
        "li %[result], -1\n"
        "2:\n"
        : [fixup] "=&r"(fixup), [loaded] "=&r"(loaded), [result] "=&r"(result)
        : [slot] "r"(slot), [source] "r"(source)
        : "memory");

    irq_restore(saved_status);
    if (result == 0) *value = (uint8_t)loaded;
    return result;
}

int fault_access_store_u8(uint8_t* destination, uint8_t value) {
    CpuLocal* cpu = cpulocal_get();
    if (!cpu || !destination) return -1;

    volatile uintptr_t* slot = &cpu->user_access_fixup;
    uint32_t saved_status = irq_save_disable();
    uintptr_t fixup;
    uint32_t stored = value;
    int result;

    __asm__ volatile(
        "la %[fixup], 1f\n"
        "sw %[fixup], 0(%[slot])\n"
        "sb %[stored], 0(%[destination])\n"
        "sync\n"
        "sll $zero, $zero, 1\n"
        "sll $zero, $zero, 1\n"
        "sw $zero, 0(%[slot])\n"
        "move %[result], $zero\n"
        "b 2f\n"
        "nop\n"
        "1:\n"
        "sw $zero, 0(%[slot])\n"
        "li %[result], -1\n"
        "2:\n"
        : [fixup] "=&r"(fixup), [result] "=&r"(result)
        : [slot] "r"(slot), [destination] "r"(destination), [stored] "r"(stored)
        : "memory");

    if (result == 0) vipt_dcache_wbinv_all_colors((uintptr_t)destination, 1U);
    irq_restore(saved_status);
    return result;
}

int fault_access_copy(void* destination, const void* source, size_t size) {
    if (size == 0) return 0;
    CpuLocal* cpu = cpulocal_get();
    if (!cpu || !destination || !source) return -1;

    volatile uintptr_t* slot = &cpu->user_access_fixup;
    uint32_t saved_status = irq_save_disable();
    vipt_dcache_wbinv_all_colors((uintptr_t)source, size);
    uintptr_t d = (uintptr_t)destination;
    uintptr_t s = (uintptr_t)source;
    size_t rem = size;
    uintptr_t fixup;
    uint32_t tmp;
    int result;

    __asm__ volatile(
        ".set noreorder\n"
        "la %[fixup], 5f\n"
        "sw %[fixup], 0(%[slot])\n"
        "xor %[tmp], %[d], %[s]\n"
        "andi %[tmp], %[tmp], 3\n"
        "bne %[tmp], $zero, 3f\n"
        "nop\n"
        "0:\n"
        "beqz %[rem], 4f\n"
        "andi %[tmp], %[d], 3\n"
        "beqz %[tmp], 1f\n"
        "nop\n"
        "lbu %[tmp], 0(%[s])\n"
        "addiu %[s], %[s], 1\n"
        "sb %[tmp], 0(%[d])\n"
        "addiu %[d], %[d], 1\n"
        "b 0b\n"
        "addiu %[rem], %[rem], -1\n"
        "1:\n"
        "sltiu %[tmp], %[rem], 4\n"
        "bne %[tmp], $zero, 3f\n"
        "nop\n"
        "lw %[tmp], 0(%[s])\n"
        "addiu %[s], %[s], 4\n"
        "sw %[tmp], 0(%[d])\n"
        "addiu %[d], %[d], 4\n"
        "b 1b\n"
        "addiu %[rem], %[rem], -4\n"
        "3:\n"
        "beqz %[rem], 4f\n"
        "nop\n"
        "lbu %[tmp], 0(%[s])\n"
        "addiu %[s], %[s], 1\n"
        "sb %[tmp], 0(%[d])\n"
        "addiu %[d], %[d], 1\n"
        "b 3b\n"
        "addiu %[rem], %[rem], -1\n"
        "4:\n"
        "sync\n"
        "sll $zero, $zero, 1\n"
        "sll $zero, $zero, 1\n"
        "sw $zero, 0(%[slot])\n"
        "b 6f\n"
        "move %[result], $zero\n"
        "5:\n"
        "sw $zero, 0(%[slot])\n"
        "li %[result], -1\n"
        "6:\n"
        ".set reorder\n"
        : [fixup] "=&r"(fixup), [d] "+&r"(d), [s] "+&r"(s),
          [rem] "+&r"(rem), [tmp] "=&r"(tmp), [result] "=&r"(result)
        : [slot] "r"(slot)
        : "memory");

    if (result == 0) vipt_dcache_wbinv_all_colors((uintptr_t)destination, size);
    irq_restore(saved_status);
    return result;
}
