#include "cpulocal.h"
#include "fault_access.h"
#include "user_access.h"
#include <stddef.h>
#include <stdint.h>

extern void mips32_dcache_wbinv_kseg0_range(uintptr_t kseg0_start, size_t size);

static inline uint32_t irq_save_disable(void) {
    uint32_t status;
    __asm__ volatile("mfc0 %0, $12" : "=r"(status));
    if ((status & 1U) != 0U) {
        uint32_t disabled = status & ~1U;
        __asm__ volatile(
            "mtc0 %0, $12\n"
            "sll $zero, $zero, 1\n"
            "sll $zero, $zero, 1\n"
            "sll $zero, $zero, 1\n"
            "sll $zero, $zero, 1\n"
            :: "r"(disabled) : "memory");
    }
    return status;
}

static inline void irq_restore(uint32_t status) {
    if ((status & 1U) != 0U) {
        __asm__ volatile(
            "mtc0 %0, $12\n"
            "sll $zero, $zero, 1\n"
            "sll $zero, $zero, 1\n"
            "sll $zero, $zero, 1\n"
            "sll $zero, $zero, 1\n"
            :: "r"(status) : "memory");
    }
}

int fault_access_load_u8(const uint8_t* source, uint8_t* value) {
    CpuLocal* cpu = cpulocal_get();
    if (!cpu || !source || !value) return -1;

    volatile uintptr_t* slot = &cpu->user_access_fixup;
    uint32_t saved_status = irq_save_disable();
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

    if (result == 0) {
        mips32_dcache_wbinv_kseg0_range((uintptr_t)destination, 1U);
    }
    irq_restore(saved_status);
    return result;
}

int fault_access_copy(void* destination, const void* source, size_t size) {
    if (size == 0) return 0;
    CpuLocal* cpu = cpulocal_get();
    if (!cpu || !destination || !source) return -1;

    volatile uintptr_t* slot = &cpu->user_access_fixup;
    uint32_t saved_status = irq_save_disable();
    uintptr_t d = (uintptr_t)destination;
    uintptr_t s = (uintptr_t)source;
    size_t rem = size;
    uintptr_t fixup;
    uint32_t tmp;
    int result;

    // Source color was already synced by mmu_translate_user() when translating
    // a KUSEG user page. After writing, flush only the touched destination
    // cachelines (Hit_Writeback_Inv_D) instead of wbinv_all().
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

    if (result == 0) {
        mips32_dcache_wbinv_kseg0_range((uintptr_t)destination, size);
    }
    irq_restore(saved_status);
    return result;
}

int arch_fault_copy_cstr(char* kernel_dst, const uint8_t* kernel_src,
                         size_t max_len, size_t* out_len) {
    if (max_len == 0U) {
        if (out_len) *out_len = 0U;
        return 0;
    }
    CpuLocal* cpu = cpulocal_get();
    if (!cpu || !kernel_dst || !kernel_src) return -1;

    volatile uintptr_t* slot = &cpu->user_access_fixup;
    uint32_t saved_status = irq_save_disable();
    uintptr_t d = (uintptr_t)kernel_dst;
    uintptr_t s = (uintptr_t)kernel_src;
    size_t rem = max_len;
    uintptr_t fixup;
    uint32_t byte;
    int result;

    __asm__ volatile(
        ".set noreorder\n"
        "la %[fixup], 3f\n"
        "sw %[fixup], 0(%[slot])\n"
        "0:\n"
        "beqz %[rem], 1f\n"
        "nop\n"
        "lbu %[byte], 0(%[s])\n"
        "addiu %[s], %[s], 1\n"
        "sb %[byte], 0(%[d])\n"
        "addiu %[d], %[d], 1\n"
        "beqz %[byte], 2f\n"
        "addiu %[rem], %[rem], -1\n"
        "b 0b\n"
        "nop\n"
        "1:\n"
        "sw $zero, 0(%[slot])\n"
        "b 4f\n"
        "move %[result], $zero\n"
        "2:\n"
        "sw $zero, 0(%[slot])\n"
        "b 4f\n"
        "li %[result], 1\n"
        "3:\n"
        "sw $zero, 0(%[slot])\n"
        "li %[result], -1\n"
        "4:\n"
        ".set reorder\n"
        : [fixup] "=&r"(fixup), [d] "+&r"(d), [s] "+&r"(s),
          [rem] "+&r"(rem), [byte] "=&r"(byte), [result] "=&r"(result)
        : [slot] "r"(slot)
        : "memory");

    irq_restore(saved_status);
    if (out_len) {
        if (result == 1) {
            *out_len = (size_t)(d - (uintptr_t)kernel_dst - 1U);
        } else if (result == 0) {
            *out_len = max_len;
        } else {
            *out_len = (size_t)(d - (uintptr_t)kernel_dst);
        }
    }
    return result;
}

// MIPS32 uses KSEG0 color-aware translation via core/user_access.c slow path.
int arch_user_copy_from(void* kernel_dst, uintptr_t user_src, size_t size) {
    (void)kernel_dst;
    (void)user_src;
    (void)size;
    return -1;
}

int arch_user_copy_to(uintptr_t user_dst, const void* kernel_src, size_t size) {
    (void)user_dst;
    (void)kernel_src;
    (void)size;
    return -1;
}

int arch_user_copy_string(char* kernel_dst, size_t dst_size, uintptr_t user_src) {
    (void)kernel_dst;
    (void)dst_size;
    (void)user_src;
    return -2;
}

int arch_user_range_accessible(uintptr_t user_addr, size_t size, int write_access) {
    (void)user_addr;
    (void)size;
    (void)write_access;
    return 0;
}
