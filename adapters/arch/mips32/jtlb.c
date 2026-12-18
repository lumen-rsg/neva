#include "jtlb.h"
#include "address_space_arch.h"
#include "cpulocal.h"
#include "physical_access.h"
#include "pmm.h"
#include <stddef.h>

static AddressSpace* g_active_space[MAX_CPUS];

static inline void cp0_ssnop_4(void) {
    __asm__ volatile(
        "sll $zero, $zero, 1\n"
        "sll $zero, $zero, 1\n"
        "sll $zero, $zero, 1\n"
        "sll $zero, $zero, 1\n"
        ::: "memory"
    );
}

static inline void write_pagemask(uint32_t val) {
    __asm__ volatile("mtc0 %0, $5" :: "r"(val) : "memory");
    cp0_ssnop_4();
}

static inline void write_wired(uint32_t val) {
    __asm__ volatile("mtc0 %0, $6" :: "r"(val) : "memory");
    cp0_ssnop_4();
}

static inline uint32_t read_entryhi(void) {
    uint32_t val;
    __asm__ volatile("mfc0 %0, $10" : "=r"(val));
    return val;
}

static inline void write_entryhi(uint32_t val) {
    __asm__ volatile("mtc0 %0, $10" :: "r"(val) : "memory");
    cp0_ssnop_4();
}

static inline void write_entrylo0(uint32_t val) {
    __asm__ volatile("mtc0 %0, $2" :: "r"(val) : "memory");
    cp0_ssnop_4();
}

static inline void write_entrylo1(uint32_t val) {
    __asm__ volatile("mtc0 %0, $3" :: "r"(val) : "memory");
    cp0_ssnop_4();
}

static inline void write_index(uint32_t val) {
    __asm__ volatile("mtc0 %0, $0" :: "r"(val) : "memory");
    cp0_ssnop_4();
}

static inline int32_t tlb_probe(void) {
    int32_t idx;
    __asm__ volatile("tlbp" ::: "memory");
    cp0_ssnop_4();
    __asm__ volatile("mfc0 %0, $0" : "=r"(idx));
    return idx;
}

static inline void tlb_read(void) {
    __asm__ volatile("tlbr" ::: "memory");
    cp0_ssnop_4();
}

static inline void tlb_write_indexed(void) {
    __asm__ volatile("tlbwi" ::: "memory");
    cp0_ssnop_4();
}

static inline void tlb_write_random(void) {
    __asm__ volatile("tlbwr" ::: "memory");
    cp0_ssnop_4();
}

static uint32_t dummy_vpn2_for_index(uint32_t idx) {
    // Unique invalid KSEG0 VPN2 per slot prevents duplicate-entry TLB shutdown.
    return 0x80000000U + (idx << 13);
}

void mips32_jtlb_init(void) {
    write_pagemask(0U);
    write_wired(0U);
    write_entrylo0(0U);
    write_entrylo1(0U);
    for (uint32_t i = 0U; i < MIPS32_JTLB_ENTRIES; i++) {
        write_entryhi(dummy_vpn2_for_index(i));
        write_index(i);
        tlb_write_indexed();
    }
    write_entryhi(0U);
}

void mips32_jtlb_set_active_space(uint32_t cpu, AddressSpace* as) {
    if (cpu < MAX_CPUS) {
        g_active_space[cpu] = as;
    }
}

AddressSpace* mips32_jtlb_active_space(uint32_t cpu) {
    return cpu < MAX_CPUS ? g_active_space[cpu] : NULL;
}

static uint32_t encode_entrylo(uint64_t pte) {
    if ((pte & PTE_VALID) == 0ULL) {
        return 0U;
    }
    uint32_t paddr = (uint32_t)(pte & PTE_OUTPUT_ADDRESS_MASK);
    uint32_t cca = (pte & PTE_ATTR_DEVICE) ? MIPS_TLB_CCA_UNCACHED : MIPS_TLB_CCA_CACHED_WB;
    uint32_t lo = ((paddr >> 12) << MIPS_TLB_PFN_SHIFT) | cca | MIPS_TLB_VALID;
    if ((pte & PTE_RO) == 0ULL) {
        lo |= MIPS_TLB_DIRTY;
    }
    if ((pte & PTE_NG) == 0ULL) {
        lo |= MIPS_TLB_GLOBAL;
    }
    return lo;
}

uint64_t mips32_jtlb_lookup_pte(const AddressSpace* as, uintptr_t vaddr) {
    if (!as || !as->pgd || vaddr > MMU_USER_VA_TOP) {
        return 0ULL;
    }
    const uint32_t* pgd = (const uint32_t*)as->pgd;
    uint32_t pgd_idx = (uint32_t)(vaddr >> MMU_PGD_SHIFT) & 0x3FFU;
    uint32_t pt_phys = pgd[pgd_idx];
    if (pt_phys == 0U) {
        return 0ULL;
    }
    const uint64_t* pt = (const uint64_t*)physical_to_kernel((uintptr_t)pt_phys);
    uint32_t pt_idx = (uint32_t)(vaddr >> MMU_PTE_SHIFT) & 0x1FFU;
    return pt[pt_idx];
}

int mips32_jtlb_map_page(AddressSpace* as, uintptr_t vaddr, uintptr_t paddr, uint64_t flags) {
    if (!as || !as->pgd || vaddr > MMU_USER_VA_TOP || (vaddr & (MMU_PAGE_SIZE - 1U)) != 0U
        || (paddr & (MMU_PAGE_SIZE - 1U)) != 0U) {
        return -1;
    }
    uint32_t* pgd = (uint32_t*)as->pgd;
    uint32_t pgd_idx = (uint32_t)(vaddr >> MMU_PGD_SHIFT) & 0x3FFU;
    uint32_t pt_phys = pgd[pgd_idx];
    if (pt_phys == 0U) {
        uintptr_t new_pt = pmm_alloc_page();
        if (new_pt == 0U) {
            return -1;
        }
        (void)pmm_frame_set_kind(new_pt, PMM_FRAME_PAGE_TABLE);
        uint64_t* pt_ptr = (uint64_t*)physical_to_kernel(new_pt);
        for (size_t i = 0; i < MMU_PTE_PER_TABLE; i++) {
            pt_ptr[i] = 0ULL;
        }
        pt_phys = (uint32_t)new_pt;
        pgd[pgd_idx] = pt_phys;
    }
    uint64_t* pt = (uint64_t*)physical_to_kernel((uintptr_t)pt_phys);
    uint32_t pt_idx = (uint32_t)(vaddr >> MMU_PTE_SHIFT) & 0x1FFU;
    pt[pt_idx] = ((uint64_t)(uint32_t)paddr & PTE_OUTPUT_ADDRESS_MASK)
        | (flags & ~PTE_OUTPUT_ADDRESS_MASK) | PTE_VALID;
    return 0;
}

uintptr_t mips32_jtlb_unmap_page(AddressSpace* as, uintptr_t vaddr) {
    if (!as || !as->pgd || vaddr > MMU_USER_VA_TOP) {
        return 0U;
    }
    uint32_t* pgd = (uint32_t*)as->pgd;
    uint32_t pgd_idx = (uint32_t)(vaddr >> MMU_PGD_SHIFT) & 0x3FFU;
    uint32_t pt_phys = pgd[pgd_idx];
    if (pt_phys == 0U) {
        return 0U;
    }
    uint64_t* pt = (uint64_t*)physical_to_kernel((uintptr_t)pt_phys);
    uint32_t pt_idx = (uint32_t)(vaddr >> MMU_PTE_SHIFT) & 0x1FFU;
    uint64_t old = pt[pt_idx];
    pt[pt_idx] = 0ULL;
    if ((old & PTE_VALID) == 0ULL) {
        return 0U;
    }
    return (uintptr_t)(old & PTE_OUTPUT_ADDRESS_MASK);
}

int mips32_jtlb_refill(uintptr_t badvaddr) {
    if (badvaddr > MMU_USER_VA_TOP) {
        return -1;
    }
    AddressSpace* as = mips32_jtlb_active_space(0U);
    if (!as || as->asid == 0ULL) {
        return -1;
    }
    uintptr_t even_va = badvaddr & ~((uintptr_t)0x1FFFU);
    uintptr_t odd_va = even_va + MMU_PAGE_SIZE;
    uint64_t pte_even = mips32_jtlb_lookup_pte(as, even_va);
    uint64_t pte_odd = mips32_jtlb_lookup_pte(as, odd_va);
    uint64_t target_pte = (badvaddr & MMU_PAGE_SIZE) ? pte_odd : pte_even;
    if ((target_pte & PTE_VALID) == 0ULL) {
        return -1;
    }

    uint32_t entryhi = (uint32_t)(even_va & ~0x1FFFU) | ((uint32_t)as->asid & 0xFFU);
    write_pagemask(0U);
    write_entryhi(entryhi);
    int32_t idx = tlb_probe();
    write_entrylo0(encode_entrylo(pte_even));
    write_entrylo1(encode_entrylo(pte_odd));
    if (idx >= 0) {
        tlb_write_indexed();
    } else {
        tlb_write_random();
    }
    return 0;
}

int mips32_jtlb_map_kseg2_page(uintptr_t kseg2_va, uintptr_t paddr, uint32_t cca) {
    if (kseg2_va < 0xC0000000UL || (kseg2_va & 0x1FFFUL) != 0UL
        || (paddr & 0xFFFUL) != 0UL) {
        return -1;
    }
    uint32_t saved_hi = read_entryhi();
    uint32_t vpn2 = (uint32_t)(kseg2_va & ~0x1FFFUL);
    write_pagemask(0U);
    write_entryhi(vpn2);
    int32_t idx = tlb_probe();
    uint32_t lo0 = (((uint32_t)paddr >> 12) << MIPS_TLB_PFN_SHIFT)
        | cca | MIPS_TLB_VALID | MIPS_TLB_DIRTY | MIPS_TLB_GLOBAL;
    write_entrylo0(lo0);
    write_entrylo1(0U);
    if (idx >= 0) {
        tlb_write_indexed();
    } else {
        tlb_write_random();
    }
    write_entryhi(saved_hi);
    return 0;
}

void mips32_jtlb_unmap_kseg2_page(uintptr_t kseg2_va) {
    uint32_t saved_hi = read_entryhi();
    write_pagemask(0U);
    write_entryhi((uint32_t)(kseg2_va & ~0x1FFFUL));
    int32_t idx = tlb_probe();
    if (idx >= 0) {
        write_entryhi(dummy_vpn2_for_index((uint32_t)idx));
        write_entrylo0(0U);
        write_entrylo1(0U);
        tlb_write_indexed();
    }
    write_entryhi(saved_hi);
}

void mips32_cache_sync_range(uintptr_t kseg0_start, size_t bytes) {
    if (bytes == 0U) {
        return;
    }
    uintptr_t start = kseg0_start & ~((uintptr_t)(MIPS32_DCACHE_LINE - 1U));
    uintptr_t end = (kseg0_start + bytes + (MIPS32_DCACHE_LINE - 1U))
        & ~((uintptr_t)(MIPS32_DCACHE_LINE - 1U));
    for (uintptr_t addr = start; addr < end; addr += MIPS32_DCACHE_LINE) {
        __asm__ volatile("cache 0x15, 0(%0)" :: "r"(addr) : "memory");
    }
    __asm__ volatile("sync" ::: "memory");
    for (uintptr_t addr = start; addr < end; addr += MIPS32_ICACHE_LINE) {
        __asm__ volatile("cache 0x10, 0(%0)" :: "r"(addr) : "memory");
    }
    cp0_ssnop_4();
}

void asid_arch_activate(uint32_t cpu, uint16_t tag, uintptr_t pgd_physical) {
    (void)pgd_physical;
    uint32_t hi;
    __asm__ volatile("mfc0 %0, $10" : "=r"(hi));
    hi = (hi & ~0xFFU) | ((uint32_t)tag & 0xFFU);
    write_entryhi(hi);
    (void)cpu;
}

void asid_arch_invalidate(uint16_t tag, uintptr_t address, int whole_space) {
    uint32_t saved_hi = read_entryhi();
    uint32_t asid = (uint32_t)tag & 0xFFU;
    if (!whole_space) {
        uint32_t vpn2 = (uint32_t)(address & ~0x1FFFUL);
        write_entryhi(vpn2 | asid);
        int32_t idx = tlb_probe();
        if (idx >= 0) {
            write_entryhi(dummy_vpn2_for_index((uint32_t)idx));
            write_entrylo0(0U);
            write_entrylo1(0U);
            tlb_write_indexed();
        }
        write_entryhi(saved_hi);
        return;
    }

    for (uint32_t i = 0U; i < MIPS32_JTLB_ENTRIES; i++) {
        write_index(i);
        tlb_read();
        uint32_t hi = read_entryhi();
        uint32_t lo0, lo1;
        __asm__ volatile("mfc0 %0, $2" : "=r"(lo0));
        __asm__ volatile("mfc0 %0, $3" : "=r"(lo1));
        int is_global = ((lo0 & MIPS_TLB_GLOBAL) != 0U) && ((lo1 & MIPS_TLB_GLOBAL) != 0U);
        if (!is_global && (hi & 0xFFU) == asid) {
            write_entryhi(dummy_vpn2_for_index(i));
            write_entrylo0(0U);
            write_entrylo1(0U);
            tlb_write_indexed();
        }
    }
    write_entryhi(saved_hi);
}

void address_space_arch_invalidate_all(void) {
    mips32_jtlb_init();
}

void address_space_arch_invalidate_global_page(uintptr_t address) {
    mips32_jtlb_unmap_kseg2_page(address);
}
