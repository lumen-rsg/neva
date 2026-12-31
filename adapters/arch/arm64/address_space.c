#include "address_space_arch.h"

void asid_arch_activate(uint32_t cpu, uint16_t tag, uintptr_t pgd_physical) {
    (void)cpu;
    uint64_t ttbr0 = ((uint64_t)tag << 48) | pgd_physical;
    // PTE publishers already issue dsb ishst; TTBR0/ASID switch only requires
    // context synchronization (isb) after updating ttbr0_el1.
    __asm__ volatile("msr ttbr0_el1, %0\nisb" : : "r"(ttbr0) : "memory");
}

void asid_arch_invalidate(uint16_t tag, uintptr_t address, int whole_space) {
    uint64_t value = (uint64_t)tag << 48;
    if (whole_space) {
        __asm__ volatile("dsb ishst\ntlbi aside1is, %0\ndsb ish\nisb"
                         : : "r"(value) : "memory");
    } else {
        // Leaf-only invalidation preserves L0/L1/L2 page-walk caches.
        value |= (address >> 12) & 0xFFFFFFFFFFFFULL;
        __asm__ volatile("dsb ishst\ntlbi vale1is, %0\ndsb ish\nisb"
                         : : "r"(value) : "memory");
    }
}

void address_space_arch_invalidate_all(void) {
    __asm__ volatile("dsb ishst\ntlbi vmalle1is\ndsb ish\nisb" ::: "memory");
}

void address_space_arch_invalidate_global_page(uintptr_t address) {
    uint64_t value = (address >> 12) & 0xFFFFFFFFFFFFULL;
    __asm__ volatile("dsb ishst\ntlbi vaae1is, %0\ndsb ish\nisb"
                     : : "r"(value) : "memory");
}
