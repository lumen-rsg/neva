#include "mmu.h"
#include "address_space_arch.h"
#include "asid.h"
#include "cpulocal.h"
#include "debug.h"
#include "kernel_address.h"
#include "panic.h"
#include "physical_access.h"
#include "pmm.h"
#include "vm.h"
#include "vm_failure.h"
#include "vm_object.h"
#include <stddef.h>
#include <stdint.h>

#ifndef PTE_SW_COW
#define PTE_SW_COW PTE_COW
#endif

#define MIPS32_PGD_ENTRIES   1024U
#define MIPS32_JTLB_ENTRIES  32U
#define MIPS32_DCACHE_WAYS_DEFAULT   4U
#define MIPS32_DCACHE_WAY_SZ_DEFAULT 0x4000U
#define MIPS32_ICACHE_SIZE_DEFAULT   0x8000U
#define MIPS32_CACHE_LINE_DEFAULT    64U
#define MIPS32_ASID_MASK     0xFFU

static AddressSpace kernel_as = { 0 };
static AddressSpace* g_active_space = NULL;

// Fast assembly TLB refill state read by boot/mips32/vectors.S.
uint32_t g_mips32_active_pgd = 0U;
uint32_t g_mips32_tlb_scratch[4] = { 0 };

// Per-CPU last-verified executable return PC page cache (evicts NX check walk).
static AddressSpace* g_last_exec_as = NULL;
static uintptr_t g_last_exec_pc_page = (uintptr_t)-1;

static inline void mips32_reset_exec_pc_cache(void) {
    g_last_exec_as = NULL;
    g_last_exec_pc_page = (uintptr_t)-1;
}

static uint32_t g_cache_probed = 0U;
static uint32_t g_dcache_line = MIPS32_CACHE_LINE_DEFAULT;
static uint32_t g_icache_line = MIPS32_CACHE_LINE_DEFAULT;
static uint32_t g_dcache_ways = MIPS32_DCACHE_WAYS_DEFAULT;
static uint32_t g_dcache_way_sz = MIPS32_DCACHE_WAY_SZ_DEFAULT;
static uint32_t g_dcache_size = MIPS32_DCACHE_WAYS_DEFAULT * MIPS32_DCACHE_WAY_SZ_DEFAULT;
static uint32_t g_icache_ways = 4U;
static uint32_t g_icache_way_sz = MIPS32_ICACHE_SIZE_DEFAULT / 4U;
static uint32_t g_icache_size = MIPS32_ICACHE_SIZE_DEFAULT;

static void mips32_probe_cache_geometry(void) {
    if (g_cache_probed) return;
    uint32_t cfg1 = 0U;
    __asm__ volatile("mfc0 %0, $16, 1" : "=r"(cfg1));

    uint32_t dl = (cfg1 >> 10) & 7U;
    if (dl >= 1U && dl <= 6U) {
        uint32_t ds = (cfg1 >> 13) & 7U;
        uint32_t da = (cfg1 >> 7) & 7U;
        uint32_t dline = 2U << dl;
        uint32_t dsets = (ds == 7U) ? 32U : (64U << ds);
        uint32_t dways = da + 1U;
        g_dcache_line = dline;
        g_dcache_ways = dways;
        g_dcache_way_sz = dsets * dline;
        g_dcache_size = g_dcache_way_sz * dways;
    }

    uint32_t il = (cfg1 >> 19) & 7U;
    if (il >= 1U && il <= 6U) {
        uint32_t is = (cfg1 >> 22) & 7U;
        uint32_t ia = (cfg1 >> 16) & 7U;
        uint32_t iline = 2U << il;
        uint32_t isets = (is == 7U) ? 32U : (64U << is);
        uint32_t iways = ia + 1U;
        g_icache_line = iline;
        g_icache_ways = iways;
        g_icache_way_sz = isets * iline;
        g_icache_size = g_icache_way_sz * iways;
    }
    g_cache_probed = 1U;
}

// ============================================================================
// VIPT Cache & JTLB Hardware Helpers (BMIPS4380 MIPS32r1)
// ============================================================================

void mips32_dcache_wbinv_all(void) {
    mips32_probe_cache_geometry();
    uint32_t line = g_dcache_line;
    uint32_t total = g_dcache_size;
    for (uint32_t off = 0; off < total; off += line) {
        uintptr_t addr = 0x80000000UL + off;
        __asm__ volatile("cache 0x01, 0(%0)" :: "r"(addr) : "memory");
    }
    __asm__ volatile("sync" ::: "memory");
}

static void mips32_dcache_wbinv_color(uint32_t color) {
    mips32_probe_cache_geometry();
    uint32_t line = g_dcache_line;
    uint32_t ways = g_dcache_ways;
    uint32_t way_sz = g_dcache_way_sz;
    uint32_t colors = (way_sz > MMU_PAGE_SIZE) ? (way_sz / MMU_PAGE_SIZE) : 1U;
    uint32_t c = (color & (colors - 1U)) << 12;
    for (uint32_t way = 0; way < ways; way++) {
        uintptr_t base = 0x80000000UL + (way * way_sz) + c;
        for (uint32_t off = 0; off < MMU_PAGE_SIZE; off += line) {
            uintptr_t addr = base + off;
            __asm__ volatile("cache 0x01, 0(%0)" :: "r"(addr) : "memory");
        }
    }
    __asm__ volatile("sync" ::: "memory");
}

void mips32_dcache_wbinv_kseg0_range(uintptr_t kseg0_start, size_t size) {
    if (size == 0U || (kseg0_start & 0xE0000000UL) != 0x80000000UL) return;
    mips32_probe_cache_geometry();
    uint32_t line = g_dcache_line;
    uintptr_t p = kseg0_start & ~(uintptr_t)(line - 1U);
    uintptr_t end = kseg0_start + size;
    if (end < kseg0_start) end = 0x9FFFFFFFUL;
    while (p < end) {
        __asm__ volatile("cache 0x15, 0(%0)" :: "r"(p) : "memory");
        p += line;
    }
    __asm__ volatile("sync" ::: "memory");
}

static void mips32_dcache_wbinv_kseg0_page(uintptr_t paddr) {
    if (paddr >= KERNEL_DIRECT_LIMIT) return;
    mips32_probe_cache_geometry();
    uint32_t line = g_dcache_line;
    uintptr_t base = 0x80000000UL + (paddr & ~((uintptr_t)MMU_PAGE_SIZE - 1U));
    for (uint32_t off = 0; off < MMU_PAGE_SIZE; off += line) {
        uintptr_t addr = base + off;
        __asm__ volatile("cache 0x15, 0(%0)" :: "r"(addr) : "memory");
    }
    __asm__ volatile("sync" ::: "memory");
}

static void mips32_icache_inv_color(uint32_t color) {
    uint32_t line = g_icache_line;
    uint32_t ways = g_icache_ways;
    uint32_t way_sz = g_icache_way_sz;
    uint32_t colors = (way_sz > MMU_PAGE_SIZE) ? (way_sz / MMU_PAGE_SIZE) : 1U;
    uint32_t c = (color & (colors - 1U)) << 12;
    for (uint32_t way = 0; way < ways; way++) {
        uintptr_t base = 0x80000000UL + (way * way_sz) + c;
        for (uint32_t off = 0; off < MMU_PAGE_SIZE; off += line) {
            uintptr_t addr = base + off;
            __asm__ volatile("cache 0x00, 0(%0)" :: "r"(addr) : "memory");
        }
    }
}

static void mips32_icache_inv_page(uintptr_t vaddr, uintptr_t paddr) {
    mips32_probe_cache_geometry();
    // Ensure written instructions reach PoU before invalidating L1 I-cache.
    mips32_dcache_wbinv_kseg0_page(paddr);
    uintptr_t dmask = (g_dcache_way_sz > MMU_PAGE_SIZE)
        ? (uintptr_t)(g_dcache_way_sz - MMU_PAGE_SIZE) : 0UL;
    if (((vaddr ^ paddr) & dmask) != 0UL) {
        mips32_dcache_wbinv_color((uint32_t)(vaddr >> 12));
    }
    mips32_icache_inv_color((uint32_t)(vaddr >> 12));
    uintptr_t imask = (g_icache_way_sz > MMU_PAGE_SIZE)
        ? (uintptr_t)(g_icache_way_sz - MMU_PAGE_SIZE) : 0UL;
    if (((vaddr ^ paddr) & imask) != 0UL) {
        mips32_icache_inv_color((uint32_t)(paddr >> 12));
    }
    __asm__ volatile(
        "sync\n"
        "sll $zero, $zero, 1\n"
        "sll $zero, $zero, 1\n"
        "sll $zero, $zero, 1\n"
        "sll $zero, $zero, 1\n"
        ::: "memory");
}

static void mips32_icache_inv_all(void) {
    mips32_probe_cache_geometry();
    uint32_t line = g_icache_line;
    uint32_t total = g_icache_size;
    for (uint32_t off = 0; off < total; off += line) {
        uintptr_t addr = 0x80000000UL + off;
        __asm__ volatile("cache 0x00, 0(%0)" :: "r"(addr) : "memory");
    }
    __asm__ volatile(
        "sync\n"
        "sll $zero, $zero, 1\n"
        "sll $zero, $zero, 1\n"
        "sll $zero, $zero, 1\n"
        "sll $zero, $zero, 1\n"
        ::: "memory");
}

static void mips32_sync_user_color(uintptr_t vaddr, uintptr_t paddr) {
    mips32_probe_cache_geometry();
    uintptr_t color_mask = (g_dcache_way_sz > MMU_PAGE_SIZE)
        ? (uintptr_t)(g_dcache_way_sz - MMU_PAGE_SIZE)
        : 0UL;
    // Matching VIPT color maps KSEG0 and KUSEG to the identical D-cache set
    // and physical tag, so zero cache maintenance is required.
    if (((vaddr ^ paddr) & color_mask) == 0UL) {
        return;
    }
    mips32_dcache_wbinv_kseg0_page(paddr);
    mips32_dcache_wbinv_color((uint32_t)(vaddr >> 12));
}

static inline void cp0_hazard(void) {
    __asm__ volatile(
        "sll $zero, $zero, 1\n"
        "sll $zero, $zero, 1\n"
        "sll $zero, $zero, 1\n"
        "sll $zero, $zero, 1\n"
        ::: "memory");
}

static uint32_t pte_to_entrylo(uint64_t pte) {
    if ((pte & PTE_VALID) == 0ULL) return 0U;
    uintptr_t pa = (uintptr_t)(pte & PTE_OUTPUT_ADDRESS_MASK);
    uint32_t pfn = (uint32_t)(pa >> MMU_PAGE_SHIFT);
    uint32_t cca = (pte & PTE_ATTR_DEVICE) ? MIPS_TLB_CCA_UNCACHED
                                           : MIPS_TLB_CCA_CACHED_WB;
    uint32_t dirty = ((pte & (PTE_RO | PTE_SW_COW)) == 0ULL)
        ? MIPS_TLB_DIRTY : 0U;
    return (pfn << MIPS_TLB_PFN_SHIFT) | cca | dirty | MIPS_TLB_VALID;
}

static inline uint32_t read_cp0_wired(void) {
    uint32_t wired = 0U;
    __asm__ volatile("mfc0 %0, $6" : "=r"(wired));
    return (wired < MIPS32_JTLB_ENTRIES) ? wired : MIPS32_JTLB_ENTRIES;
}

static void jtlb_invalidate_all_hw(void) {
    uint32_t saved_hi;
    uint32_t wired = read_cp0_wired();
    __asm__ volatile("mfc0 %0, $10" : "=r"(saved_hi));
    __asm__ volatile("mtc0 $zero, $5" ::: "memory"); // PageMask = 0 (4 KiB)
    // Preserve persistent KSEG2 mappings wired into indices [0, wired).
    for (uint32_t idx = wired; idx < MIPS32_JTLB_ENTRIES; idx++) {
        uint32_t hi = 0x80000000U + (idx << 13);
        __asm__ volatile(
            "mtc0 %0, $0\n"
            "mtc0 %1, $10\n"
            "mtc0 $zero, $2\n"
            "mtc0 $zero, $3\n"
            "sll $zero, $zero, 1\n"
            "sll $zero, $zero, 1\n"
            "tlbwi\n"
            "sll $zero, $zero, 1\n"
            "sll $zero, $zero, 1\n"
            :: "r"(idx), "r"(hi) : "memory");
    }
    __asm__ volatile("mtc0 %0, $10" :: "r"(saved_hi) : "memory");
    cp0_hazard();
}

static void jtlb_invalidate_asid_hw(uint16_t tag) {
    uint32_t saved_hi;
    uint32_t wired = read_cp0_wired();
    __asm__ volatile("mfc0 %0, $10" : "=r"(saved_hi));
    uint32_t target = (uint32_t)tag & MIPS32_ASID_MASK;
    for (uint32_t idx = wired; idx < MIPS32_JTLB_ENTRIES; idx++) {
        uint32_t entry_hi;
        __asm__ volatile(
            "mtc0 %1, $0\n"
            "sll $zero, $zero, 1\n"
            "sll $zero, $zero, 1\n"
            "tlbr\n"
            "sll $zero, $zero, 1\n"
            "sll $zero, $zero, 1\n"
            "mfc0 %0, $10\n"
            : "=r"(entry_hi) : "r"(idx) : "memory");
        if ((entry_hi & MIPS32_ASID_MASK) == target) {
            uint32_t inv_hi = 0x80000000U + (idx << 13);
            __asm__ volatile(
                "mtc0 %0, $10\n"
                "mtc0 $zero, $2\n"
                "mtc0 $zero, $3\n"
                "sll $zero, $zero, 1\n"
                "sll $zero, $zero, 1\n"
                "tlbwi\n"
                "sll $zero, $zero, 1\n"
                "sll $zero, $zero, 1\n"
                :: "r"(inv_hi) : "memory");
        }
    }
    __asm__ volatile("mtc0 %0, $10" :: "r"(saved_hi) : "memory");
    cp0_hazard();
}

static void jtlb_invalidate_va_hw(uint16_t tag, uintptr_t vaddr) {
    uint32_t saved_hi;
    __asm__ volatile("mfc0 %0, $10" : "=r"(saved_hi));
    uint32_t probe_hi = ((uint32_t)vaddr & ~0x1FFFU)
        | ((uint32_t)tag & MIPS32_ASID_MASK);
    int32_t idx;
    __asm__ volatile(
        "mtc0 %1, $10\n"
        "sll $zero, $zero, 1\n"
        "sll $zero, $zero, 1\n"
        "tlbp\n"
        "sll $zero, $zero, 1\n"
        "sll $zero, $zero, 1\n"
        "mfc0 %0, $0\n"
        : "=r"(idx) : "r"(probe_hi) : "memory");
    if (idx >= 0) {
        uint32_t inv_hi = 0x80000000U + ((uint32_t)idx << 13);
        __asm__ volatile(
            "mtc0 %0, $10\n"
            "mtc0 $zero, $2\n"
            "mtc0 $zero, $3\n"
            "sll $zero, $zero, 1\n"
            "sll $zero, $zero, 1\n"
            "tlbwi\n"
            "sll $zero, $zero, 1\n"
            "sll $zero, $zero, 1\n"
            :: "r"(inv_hi) : "memory");
    }
    __asm__ volatile("mtc0 %0, $10" :: "r"(saved_hi) : "memory");
    cp0_hazard();
}

void asid_arch_activate(uint32_t cpu, uint16_t tag, uintptr_t pgd_physical) {
    (void)cpu;
    if (g_active_space && g_active_space->asid != tag) {
        mips32_dcache_wbinv_all();
    }
    mips32_reset_exec_pc_cache();
    g_mips32_active_pgd = (tag != 0U && pgd_physical != 0U)
        ? (uint32_t)physical_to_kernel(pgd_physical)
        : 0U;
    uint32_t hi = (uint32_t)tag & MIPS32_ASID_MASK;
    __asm__ volatile("mtc0 %0, $10" :: "r"(hi) : "memory");
    cp0_hazard();
}

void asid_arch_invalidate(uint16_t tag, uintptr_t address, int whole_space) {
    mips32_reset_exec_pc_cache();
    if (whole_space) {
        jtlb_invalidate_asid_hw(tag);
    } else {
        jtlb_invalidate_va_hw(tag, address);
    }
}

void address_space_arch_invalidate_all(void) {
    mips32_reset_exec_pc_cache();
    jtlb_invalidate_all_hw();
}

void address_space_arch_invalidate_global_page(uintptr_t address) {
    (void)address;
}

// ============================================================================
// 2-Level KUSEG Software Page Tables
// ============================================================================

static inline unsigned int pgd_index(uintptr_t vaddr) {
    return (vaddr >> MMU_PGD_SHIFT) & 0x3FFU;
}

static inline unsigned int pte_index(uintptr_t vaddr) {
    return (vaddr >> MMU_PTE_SHIFT) & 0x1FFU;
}

static inline uintptr_t pte_to_paddr(uint64_t pte) {
    return (uintptr_t)(pte & PTE_OUTPUT_ADDRESS_MASK);
}

static inline uint64_t make_page_entry(uintptr_t paddr, uint64_t flags) {
    return (flags & ~PTE_OUTPUT_ADDRESS_MASK)
        | ((uint64_t)paddr & PTE_OUTPUT_ADDRESS_MASK);
}

static uint32_t* alloc_pgd_table(void) {
    if (vm_failure_test_should_fail(VM_FAILURE_PAGE_TABLE)) return NULL;
    uintptr_t paddr = pmm_alloc_page();
    if (paddr == 0) return NULL;
    (void)pmm_frame_set_kind(paddr, PMM_FRAME_PAGE_TABLE);
    uint32_t* table = (uint32_t*)physical_to_kernel(paddr);
    for (uint32_t i = 0; i < MIPS32_PGD_ENTRIES; i++) table[i] = 0;
    return table;
}

static uint64_t* alloc_pte_table(void) {
    if (vm_failure_test_should_fail(VM_FAILURE_PAGE_TABLE)) return NULL;
    uintptr_t paddr = pmm_alloc_page();
    if (paddr == 0) return NULL;
    (void)pmm_frame_set_kind(paddr, PMM_FRAME_PAGE_TABLE);
    uint64_t* table = (uint64_t*)physical_to_kernel(paddr);
    for (uint32_t i = 0; i < MMU_PTE_PER_TABLE; i++) table[i] = 0;
    return table;
}

static uint64_t* walk_table(uint64_t* pgd_raw, uintptr_t vaddr, int alloc) {
    if (!pgd_raw || vaddr > MMU_USER_VA_TOP) return NULL;
    uint32_t* pgd = (uint32_t*)pgd_raw;
    unsigned int idx0 = pgd_index(vaddr);
    uint32_t l2_pa = pgd[idx0];
    uint64_t* l2;
    if (l2_pa != 0U) {
        l2 = (uint64_t*)physical_to_kernel((uintptr_t)l2_pa);
    } else if (alloc) {
        l2 = alloc_pte_table();
        if (!l2) return NULL;
        pgd[idx0] = (uint32_t)kernel_to_physical(l2);
    } else {
        return NULL;
    }
    return &l2[pte_index(vaddr)];
}

static inline int pte_allows_exec(uint64_t pte) {
    // Software W^X: executable pages must be valid, user, non-UXN, and read-only.
    return (pte & (PTE_VALID | PTE_USER | PTE_RO | PTE_UXN))
        == (PTE_VALID | PTE_USER | PTE_RO);
}

int mips32_try_fast_tlb_refill(uintptr_t badvaddr, int is_write, int is_exec) {
    AddressSpace* as = g_active_space;
    if (!as || as == &kernel_as || !as->pgd || as->asid == 0U
        || badvaddr > MMU_USER_VA_TOP) {
        return 0;
    }
    // Even and odd 4 KiB pages of an 8 KiB EntryHi VPN2 pair always share
    // the same L2 page table, so walk the PGD once and index the pair directly.
    uintptr_t even_va = badvaddr & ~0x1FFFUL;
    uint64_t* even_ptr = walk_table(as->pgd, even_va, 0);
    if (!even_ptr) return 0;
    int is_odd = (badvaddr & MMU_PAGE_SIZE) != 0U;
    uint64_t even_pte = even_ptr[0];
    uint64_t odd_pte = even_ptr[1];
    uint64_t pte = is_odd ? odd_pte : even_pte;
    if ((pte & (PTE_VALID | PTE_USER)) != (PTE_VALID | PTE_USER)) return 0;
    if (is_exec && !pte_allows_exec(pte)) return 0;
    if (is_write && ((pte & (PTE_RO | PTE_SW_COW)) != 0ULL
                     || (pte & PTE_UXN) == 0ULL)) {
        return 0;
    }

    // Software W^X sibling isolation: on an instruction-fetch refill, never
    // populate a non-executable sibling into the same EntryLo pair; on a data
    // refill of an NX page, do not populate an executable sibling.
    uint32_t lo0 = 0U;
    uint32_t lo1 = 0U;
    if (!is_odd) {
        lo0 = pte_to_entrylo(even_pte);
        int sib_ok = is_exec ? pte_allows_exec(odd_pte)
                             : ((odd_pte & PTE_UXN) == (even_pte & PTE_UXN));
        if (sib_ok) lo1 = pte_to_entrylo(odd_pte);
    } else {
        lo1 = pte_to_entrylo(odd_pte);
        int sib_ok = is_exec ? pte_allows_exec(even_pte)
                             : ((even_pte & PTE_UXN) == (odd_pte & PTE_UXN));
        if (sib_ok) lo0 = pte_to_entrylo(even_pte);
    }
    uint32_t hi = ((uint32_t)even_va) | ((uint32_t)as->asid & MIPS32_ASID_MASK);

    int32_t idx;
    __asm__ volatile(
        "mtc0 $zero, $5\n"
        "mtc0 %1, $10\n"
        "sll $zero, $zero, 1\n"
        "sll $zero, $zero, 1\n"
        "tlbp\n"
        "sll $zero, $zero, 1\n"
        "sll $zero, $zero, 1\n"
        "mfc0 %0, $0\n"
        : "=r"(idx) : "r"(hi) : "memory");

    __asm__ volatile(
        "mtc0 %0, $2\n"
        "mtc0 %1, $3\n"
        "sll $zero, $zero, 1\n"
        "sll $zero, $zero, 1\n"
        :: "r"(lo0), "r"(lo1) : "memory");

    if (idx >= 0) {
        __asm__ volatile("tlbwi" ::: "memory");
    } else {
        __asm__ volatile("tlbwr" ::: "memory");
    }
    cp0_hazard();
    return 1;
}

void mips32_evict_if_nx_exec_pc(AddressSpace* as, uintptr_t pc) {
    if (!as || as == &kernel_as || !as->pgd || as->asid == 0U
        || pc > MMU_USER_VA_TOP) {
        return;
    }
    uintptr_t pc_page = pc & ~((uintptr_t)MMU_PAGE_SIZE - 1U);
    if (g_last_exec_as == as && g_last_exec_pc_page == pc_page) {
        return;
    }
    uint64_t* pte_ptr = walk_table(as->pgd, pc, 0);
    if (!pte_ptr) return;
    uint64_t pte = *pte_ptr;
    if (pte_allows_exec(pte)) {
        g_last_exec_as = as;
        g_last_exec_pc_page = pc_page;
        return;
    }
    // If the return PC points into a mapped non-executable page, evict any
    // JTLB entry populated by an earlier data access so the instruction fetch
    // traps into TLBL (is_exec=1) and enforces software W^X.
    if ((pte & PTE_VALID) != 0ULL) {
        jtlb_invalidate_va_hw((uint16_t)as->asid, pc);
    }
}

// ============================================================================
// Mapping & Ownership Helpers
// ============================================================================

static int mapping_frame_acquire(uintptr_t paddr, uint64_t flags) {
    uint64_t backing = flags & PTE_BACKING_MASK;
    if (backing == PTE_BACKING_SHM || backing == PTE_BACKING_IPC
        || backing == PTE_BACKING_VM_OBJECT) {
        return pmm_frame_acquire(paddr);
    }
    return 0;
}

static void mapping_frame_release(uintptr_t paddr, uint64_t flags) {
    uint64_t backing = flags & PTE_BACKING_MASK;
    if (backing == PTE_BACKING_PRIVATE) {
        (void)pmm_frame_mapping_release(paddr);
    } else if (backing == PTE_BACKING_SHM || backing == PTE_BACKING_IPC
               || backing == PTE_BACKING_VM_OBJECT) {
        (void)pmm_frame_release(paddr);
    }
}

static int area_has_private_commit(const VmArea* area) {
    return area && (area->map_flags & VM_MAP_PRIVATE) != 0
        && (area->max_prot & VM_PROT_WRITE) != 0
        && (area->kind == VM_AREA_ANONYMOUS
            || area->kind == VM_AREA_IMAGE || area->kind == VM_AREA_HEAP
            || area->kind == VM_AREA_STACK || area->kind == VM_AREA_PAGER
            || area->kind == VM_AREA_VM_OBJECT);
}

static int user_mapping_matches_area(const AddressSpace* as, uintptr_t vaddr,
                                     uint64_t flags) {
    if ((flags & PTE_USER) == 0) return 1;
    if ((flags & PTE_NG) == 0) return 0;
    const VmArea* area = vm_area_find(&as->vm.areas, vaddr);
    if (!area || area->kind == VM_AREA_GUARD || area->prot == VM_PROT_NONE) {
        return 0;
    }

    int cow = (flags & PTE_SW_COW) != 0;
    int writable = (flags & PTE_RO) == 0 || cow;
    int executable = (flags & PTE_UXN) == 0;
    uint64_t backing = flags & PTE_BACKING_MASK;
    int clean_vm_object = area->kind == VM_AREA_VM_OBJECT
        && backing == PTE_BACKING_VM_OBJECT && !writable;
    if ((!clean_vm_object
         && writable != ((area->prot & VM_PROT_WRITE) != 0))
        || executable != ((area->prot & VM_PROT_EXEC) != 0)) {
        return 0;
    }
    if (cow && ((flags & PTE_RO) == 0
                || backing != PTE_BACKING_PRIVATE
                || (area->map_flags & VM_MAP_PRIVATE) == 0)) {
        return 0;
    }
    if (area->kind == VM_AREA_SHM) return backing == PTE_BACKING_SHM;
    if (area->kind == VM_AREA_IPC_WINDOW) return backing == PTE_BACKING_IPC;
    if (area->kind == VM_AREA_DEVICE) return backing == PTE_BACKING_DEVICE;
    if (area->kind == VM_AREA_PAGER) return backing == PTE_BACKING_VM_OBJECT;
    if (area->kind == VM_AREA_VM_OBJECT) {
        if (area->object
            && (((const VmObject*)area->object)->flags
                & VM_OBJECT_FLAG_DEVICE_APERTURE) != 0) {
            return backing == PTE_BACKING_DEVICE;
        }
        if ((area->map_flags & VM_MAP_PRIVATE) != 0) {
            return backing == PTE_BACKING_VM_OBJECT
                || backing == PTE_BACKING_PRIVATE;
        }
        return backing == PTE_BACKING_VM_OBJECT;
    }
    return backing == PTE_BACKING_PRIVATE;
}

static int map_page_internal(AddressSpace* as, uintptr_t vaddr,
                             uintptr_t paddr, uint64_t flags,
                             int materialize_commit) {
    if (!as || !as->pgd) return -1;
    if ((vaddr & (MMU_PAGE_SIZE - 1)) != 0) return -1;
    if ((paddr & (MMU_PAGE_SIZE - 1)) != 0) return -1;
    if (!user_mapping_matches_area(as, vaddr, flags)) return -1;

    int account_resident = (flags & PTE_USER) != 0
        && (flags & PTE_BACKING_MASK) != PTE_BACKING_DEVICE
        && as != &kernel_as;
    if (account_resident) {
        NevaStatus quota_status = vm_quota_resident_acquire(&as->vm);
        if (quota_status != NEVA_STATUS_OK) return quota_status;
    }

    uint64_t* pte = walk_table(as->pgd, vaddr, 1);
    if (!pte) {
        if (account_resident) vm_quota_resident_release(&as->vm);
        return -1;
    }
    if (*pte & PTE_VALID) {
        if (account_resident) vm_quota_resident_release(&as->vm);
        return -1;
    }
    if (mapping_frame_acquire(paddr, flags) < 0) {
        if (account_resident) vm_quota_resident_release(&as->vm);
        return -1;
    }

    if ((flags & PTE_UXN) == 0ULL) {
        mips32_icache_inv_page(vaddr, paddr);
    } else {
        mips32_sync_user_color(vaddr, paddr);
    }

    *pte = make_page_entry(paddr, flags);
    if (account_resident && materialize_commit
        && (flags & PTE_BACKING_MASK) == PTE_BACKING_PRIVATE) {
        vm_quota_materialize(&as->vm, vaddr);
    }
    return 0;
}

int mmu_map_page(AddressSpace* as, uintptr_t vaddr, uintptr_t paddr,
                 uint64_t flags) {
    return map_page_internal(as, vaddr, paddr, flags, 1);
}

static int mmu_share_private_page(AddressSpace* as, uintptr_t vaddr,
                                  uintptr_t paddr, uint64_t flags) {
    const VmArea* area = as ? vm_area_find(&as->vm.areas, vaddr) : NULL;
    int committed = area_has_private_commit(area);
    if ((flags & PTE_BACKING_MASK) != PTE_BACKING_PRIVATE) return -1;
    if (mmu_prepare_user_tables(as, vaddr, vaddr + MMU_PAGE_SIZE) < 0) return -1;
    if (committed
        && vm_quota_transfer_to_cow(&as->vm, vaddr) != NEVA_STATUS_OK) {
        return -1;
    }
    if (pmm_frame_share(paddr, committed) < 0) {
        if (committed) vm_quota_restore_from_cow(&as->vm, vaddr);
        return -1;
    }
    int result = map_page_internal(as, vaddr, paddr, flags, 0);
    if (result < 0) {
        pmm_frame_share_rollback(paddr, committed);
        if (committed) vm_quota_restore_from_cow(&as->vm, vaddr);
    }
    return result;
}

int mmu_remap_page(AddressSpace* as, uintptr_t vaddr, uint64_t flags) {
    if (!as || !as->pgd) return -1;
    if (!user_mapping_matches_area(as, vaddr, flags)) return -1;

    uint64_t* pte = walk_table(as->pgd, vaddr, 0);
    if (!pte || !(*pte & PTE_VALID)) return -1;

    uintptr_t paddr = pte_to_paddr(*pte);
    uint64_t old_flags = *pte & ~PTE_OUTPUT_ADDRESS_MASK;
    if ((old_flags & PTE_BACKING_MASK) != (flags & PTE_BACKING_MASK)) return -1;
    *pte = make_page_entry(paddr, flags);
    if ((flags & PTE_UXN) == 0ULL) mips32_icache_inv_page(vaddr, paddr);
    mmu_tlb_invalidate_page(as, vaddr);
    return 0;
}

uint64_t mmu_private_page_flags(uintptr_t paddr, VmProt prot) {
    uint64_t flags = (prot & VM_PROT_WRITE) != 0
        ? PTE_USER_PRIVATE_RW : PTE_USER_PRIVATE_RO;
    if ((prot & VM_PROT_EXEC) != 0) flags = PTE_USER_PRIVATE_RX;
    if ((prot & VM_PROT_WRITE) != 0 && pmm_frame_refcount(paddr) > 1) {
        flags |= PTE_RO | PTE_SW_COW;
    }
    return flags;
}

void mmu_remap_private_range(AddressSpace* as, uintptr_t start,
                             uintptr_t end, VmProt prot) {
    if (!as || !as->pgd || start >= end) return;
    start &= ~((uintptr_t)MMU_PAGE_SIZE - 1U);
    uint32_t* pgd = (uint32_t*)as->pgd;
    int changed = 0;

    for (uintptr_t va = start; va < end; ) {
        unsigned int idx0 = pgd_index(va);
        if (pgd[idx0] == 0U) {
            uintptr_t next = ((va >> MMU_PGD_SHIFT) + 1U) << MMU_PGD_SHIFT;
            if (next <= va || next >= end) break;
            va = next;
            continue;
        }
        uint64_t* l2 = (uint64_t*)physical_to_kernel((uintptr_t)pgd[idx0]);
        uintptr_t l1_end = ((va >> MMU_PGD_SHIFT) + 1U) << MMU_PGD_SHIFT;
        uintptr_t slice_end = (l1_end > va && l1_end < end) ? l1_end : end;
        while (va < slice_end) {
            uint64_t* pte = &l2[pte_index(va)];
            if (*pte & PTE_VALID) {
                uintptr_t paddr = pte_to_paddr(*pte);
                uint64_t old_flags = *pte & ~PTE_OUTPUT_ADDRESS_MASK;
                uint64_t new_flags = mmu_private_page_flags(paddr, prot);
                if ((old_flags & PTE_BACKING_MASK) == (new_flags & PTE_BACKING_MASK)
                    && user_mapping_matches_area(as, va, new_flags)) {
                    if ((prot & VM_PROT_EXEC) != 0) mmu_sync_instruction_page(paddr);
                    uint64_t new_pte = make_page_entry(paddr, new_flags);
                    if (*pte != new_pte) {
                        *pte = new_pte;
                        changed = 1;
                    }
                }
            }
            uintptr_t next = va + MMU_PAGE_SIZE;
            if (next <= va) goto done;
            va = next;
        }
    }
done:
    if (changed) mmu_tlb_invalidate_address_space(as);
}

int mmu_get_cow_page(AddressSpace* as, uintptr_t vaddr,
                     uintptr_t* out_paddr) {
    if (!as || !as->pgd || !out_paddr) return -1;
    uint64_t* pte = walk_table(as->pgd, vaddr, 0);
    if (!pte || !(*pte & PTE_VALID) || !(*pte & PTE_USER)
        || (*pte & PTE_BACKING_MASK) != PTE_BACKING_PRIVATE
        || (*pte & PTE_SW_COW) == 0 || (*pte & PTE_RO) == 0) {
        return -1;
    }
    uintptr_t paddr = pte_to_paddr(*pte);
    mips32_sync_user_color(vaddr, paddr);
    *out_paddr = paddr;
    return 0;
}

int mmu_resolve_cow_page(AddressSpace* as, uintptr_t vaddr,
                         uintptr_t expected_paddr,
                         uintptr_t replacement_paddr) {
    if (!as || !as->pgd || expected_paddr == 0
        || (expected_paddr & (MMU_PAGE_SIZE - 1U)) != 0
        || (replacement_paddr != 0
            && (replacement_paddr & (MMU_PAGE_SIZE - 1U)) != 0)) {
        return -1;
    }
    uint64_t* pte = walk_table(as->pgd, vaddr, 0);
    if (!pte || !(*pte & PTE_VALID) || !(*pte & PTE_USER)
        || (*pte & PTE_BACKING_MASK) != PTE_BACKING_PRIVATE
        || (*pte & PTE_SW_COW) == 0 || (*pte & PTE_RO) == 0
        || pte_to_paddr(*pte) != expected_paddr) {
        return -1;
    }

    uintptr_t new_paddr = replacement_paddr != 0
        ? replacement_paddr : expected_paddr;
    uint64_t flags = (*pte & ~PTE_OUTPUT_ADDRESS_MASK)
        & ~(PTE_RO | PTE_SW_COW);
    if (!user_mapping_matches_area(as, vaddr, flags)) return -1;

    mips32_sync_user_color(vaddr, new_paddr);
    *pte = make_page_entry(new_paddr, flags);
    mmu_tlb_invalidate_page(as, vaddr);
    if (replacement_paddr != 0) {
        mapping_frame_release(expected_paddr,
                              PTE_USER_PRIVATE_RO | PTE_SW_COW);
    }
    return 0;
}

uintptr_t mmu_unmap_page(AddressSpace* as, uintptr_t vaddr) {
    if (!as || !as->pgd) return 0;
    uint64_t* pte = walk_table(as->pgd, vaddr, 0);
    if (!pte || !(*pte & PTE_VALID)) return 0;

    uintptr_t paddr = pte_to_paddr(*pte);
    uint64_t flags = *pte & ~PTE_OUTPUT_ADDRESS_MASK;
    mips32_sync_user_color(vaddr, paddr);
    int account_resident = (flags & PTE_USER) != 0
        && (flags & PTE_BACKING_MASK) != PTE_BACKING_DEVICE
        && as != &kernel_as;
    if (account_resident
        && (flags & PTE_BACKING_MASK) == PTE_BACKING_PRIVATE) {
        vm_quota_dematerialize(&as->vm, vaddr);
    }
    *pte = 0;
    mmu_tlb_invalidate_page(as, vaddr);
    mapping_frame_release(paddr, flags);
    if (account_resident) vm_quota_resident_release(&as->vm);
    return paddr;
}

static int unmap_backing_matches(uint64_t pte, int vmo_only) {
    if (!vmo_only) return 1;
    uint64_t backing = pte & PTE_BACKING_MASK;
    return backing == PTE_BACKING_VM_OBJECT || backing == PTE_BACKING_DEVICE;
}

static void mmu_unmap_range_filtered(AddressSpace* as, uintptr_t start,
                                     uintptr_t end, int vmo_only) {
    if (!as || !as->pgd || start >= end) return;
    start &= ~((uintptr_t)MMU_PAGE_SIZE - 1U);
    uint32_t* pgd = (uint32_t*)as->pgd;
    uint32_t unmapped_pages = 0U;
    int flushed_all = 0;

    for (uintptr_t va = start; va < end; ) {
        unsigned int idx0 = pgd_index(va);
        if (pgd[idx0] == 0U) {
            uintptr_t next = ((va >> MMU_PGD_SHIFT) + 1U) << MMU_PGD_SHIFT;
            if (next <= va || next >= end) break;
            va = next;
            continue;
        }
        uint64_t* l2 = (uint64_t*)physical_to_kernel((uintptr_t)pgd[idx0]);
        uintptr_t l1_end = ((va >> MMU_PGD_SHIFT) + 1U) << MMU_PGD_SHIFT;
        uintptr_t slice_end = (l1_end > va && l1_end < end) ? l1_end : end;
        while (va < slice_end) {
            uint64_t* pte = &l2[pte_index(va)];
            uint64_t entry = *pte;
            if ((entry & PTE_VALID) && unmap_backing_matches(entry, vmo_only)) {
                uintptr_t paddr = pte_to_paddr(entry);
                uint64_t flags = entry & ~PTE_OUTPUT_ADDRESS_MASK;
                uint64_t backing = flags & PTE_BACKING_MASK;
                if (!flushed_all) {
                    if (unmapped_pages < 4U) {
                        mips32_sync_user_color(va, paddr);
                    } else {
                        mips32_dcache_wbinv_all();
                        flushed_all = 1;
                    }
                }
                int account = (flags & PTE_USER) != 0
                    && backing != PTE_BACKING_DEVICE
                    && as != &kernel_as;
                if (account && backing == PTE_BACKING_PRIVATE) {
                    vm_quota_dematerialize(&as->vm, va);
                }
                *pte = 0;
                mapping_frame_release(paddr, flags);
                if (account) vm_quota_resident_release(&as->vm);
                unmapped_pages++;
            }
            uintptr_t next = va + MMU_PAGE_SIZE;
            if (next <= va) goto flush;
            va = next;
        }
    }
flush:
    if (unmapped_pages > 0U) mmu_tlb_invalidate_address_space(as);
}

void mmu_unmap_range(AddressSpace* as, uintptr_t start, uintptr_t end) {
    mmu_unmap_range_filtered(as, start, end, 0);
}

void mmu_unmap_vmo_only_range(AddressSpace* as, uintptr_t start,
                              uintptr_t end) {
    mmu_unmap_range_filtered(as, start, end, 1);
}

int mmu_prepare_user_tables(AddressSpace* as, uintptr_t start, uintptr_t end) {
    if (!as || !as->pgd || start >= end || end > USER_STACK_TOP) return -1;
    uintptr_t va = start;
    while (va < end) {
        if (!walk_table(as->pgd, va, 1)) return -1;
        uintptr_t next = ((va >> MMU_PGD_SHIFT) + 1U) << MMU_PGD_SHIFT;
        if (next <= va) return -1;
        va = next < end ? next : end;
    }
    return 0;
}

uintptr_t mmu_hide_private_page(AddressSpace* as, uintptr_t vaddr) {
    if (!as || !as->pgd) return 0;
    uint64_t* pte = walk_table(as->pgd, vaddr, 0);
    if (!pte || !(*pte & PTE_VALID)
        || (*pte & PTE_BACKING_MASK) != PTE_BACKING_PRIVATE) {
        return 0;
    }
    uintptr_t paddr = pte_to_paddr(*pte);
    mips32_sync_user_color(vaddr, paddr);
    *pte = 0;
    mmu_tlb_invalidate_page(as, vaddr);
    return paddr;
}

int mmu_restore_private_page(AddressSpace* as, uintptr_t vaddr,
                             uintptr_t paddr, uint64_t flags) {
    if (!as || !as->pgd || (flags & PTE_BACKING_MASK) != PTE_BACKING_PRIVATE
        || !user_mapping_matches_area(as, vaddr, flags)) {
        return -1;
    }
    uint64_t* pte = walk_table(as->pgd, vaddr, 0);
    if (!pte || *pte != 0) return -1;
    if ((flags & PTE_UXN) == 0ULL) {
        mips32_icache_inv_page(vaddr, paddr);
    } else {
        mips32_sync_user_color(vaddr, paddr);
    }
    *pte = make_page_entry(paddr, flags);
    mmu_tlb_invalidate_page(as, vaddr);
    return 0;
}

static int l2_table_is_empty(const uint64_t* table) {
    for (uint32_t i = 0; i < MMU_PTE_PER_TABLE; i++) {
        if (table[i] != 0ULL) return 0;
    }
    return 1;
}

void mmu_prune_empty_user_tables(AddressSpace* as, uintptr_t start,
                                 uintptr_t end) {
    if (!as || as == &kernel_as || !as->pgd || start >= end
        || end > USER_STACK_TOP) {
        return;
    }
    uint32_t* pgd = (uint32_t*)as->pgd;
    uintptr_t va = start & ~((uintptr_t)MMU_PAGE_SIZE - 1U);
    while (va < end) {
        unsigned int idx0 = pgd_index(va);
        if (pgd[idx0] != 0U) {
            uint64_t* l2 = (uint64_t*)physical_to_kernel((uintptr_t)pgd[idx0]);
            if (l2_table_is_empty(l2)) {
                pgd[idx0] = 0U;
                pmm_free_page(kernel_to_physical(l2));
            }
        }
        uintptr_t next = ((va >> MMU_PGD_SHIFT) + 1U) << MMU_PGD_SHIFT;
        if (next <= va) break;
        va = next;
    }
}

uintptr_t mmu_get_physical(AddressSpace* as, uintptr_t vaddr) {
    if (!as || !as->pgd) return 0;
    uint64_t* pte = walk_table(as->pgd, vaddr, 0);
    if (!pte || !(*pte & PTE_VALID)) return 0;
    return pte_to_paddr(*pte);
}

uintptr_t mmu_get_vmo_physical(AddressSpace* as, uintptr_t vaddr) {
    if (!as || !as->pgd) return 0;
    uint64_t* pte = walk_table(as->pgd, vaddr, 0);
    if (!pte || !(*pte & PTE_VALID) || !(*pte & PTE_USER)
        || (*pte & PTE_BACKING_MASK) != PTE_BACKING_VM_OBJECT) {
        return 0;
    }
    return pte_to_paddr(*pte);
}

int mmu_translate_user(AddressSpace* as, uintptr_t vaddr, int write_access,
                       uintptr_t* out_paddr) {
    if (!as || !as->pgd || !out_paddr || vaddr > MMU_USER_VA_TOP) return -1;
    uint64_t* pte = walk_table(as->pgd, vaddr, 0);
    if (!pte || !(*pte & PTE_VALID) || !(*pte & PTE_USER)) return -1;
    if (write_access && (*pte & PTE_RO)) return -1;

    uintptr_t paddr = pte_to_paddr(*pte);
    mips32_sync_user_color(vaddr, paddr);
    *out_paddr = paddr + (vaddr & (MMU_PAGE_SIZE - 1U));
    return 0;
}

int mmu_translate_and_pin_user_ram(AddressSpace* as, uintptr_t vaddr,
                                   int write_access, uintptr_t* out_paddr) {
    if (!as || !as->pgd || !out_paddr || vaddr > MMU_USER_VA_TOP) return -1;
    if (vm_address_pin(&as->vm) != NEVA_STATUS_OK) return -1;

    uint64_t irq_state = vm_address_lock(&as->vm);
    int result = -1;
    uint64_t* pte = walk_table(as->pgd, vaddr, 0);
    if (pte && (*pte & PTE_VALID) && (*pte & PTE_USER)) {
        uint64_t backing = *pte & PTE_BACKING_MASK;
        if (backing != PTE_BACKING_PRIVATE && backing != PTE_BACKING_SHM
            && backing != PTE_BACKING_VM_OBJECT) {
            result = -2;
        } else if (!write_access || (*pte & PTE_RO) == 0ULL) {
            uintptr_t page_paddr = pte_to_paddr(*pte);
            if (pmm_frame_pin(page_paddr) == 0) {
                mips32_sync_user_color(vaddr, page_paddr);
                *out_paddr = page_paddr + (vaddr & (MMU_PAGE_SIZE - 1U));
                result = 0;
            }
        }
    }
    vm_address_unlock(&as->vm, irq_state);
    vm_address_unpin(&as->vm);
    return result;
}

int mmu_promote_vm_object_cow(AddressSpace* as, uintptr_t vaddr,
                              uintptr_t expected_vmo_paddr,
                              uintptr_t replacement_paddr,
                              uint64_t new_flags) {
    if (!as || !as->pgd || expected_vmo_paddr == 0 || replacement_paddr == 0
        || (vaddr & (MMU_PAGE_SIZE - 1U)) != 0U
        || (replacement_paddr & (MMU_PAGE_SIZE - 1U)) != 0U
        || (new_flags & PTE_BACKING_MASK) != PTE_BACKING_PRIVATE
        || !user_mapping_matches_area(as, vaddr, new_flags)) {
        return -1;
    }
    uint64_t* pte = walk_table(as->pgd, vaddr, 0);
    if (!pte || (*pte & PTE_VALID) == 0ULL || (*pte & PTE_USER) == 0ULL
        || (*pte & PTE_BACKING_MASK) != PTE_BACKING_VM_OBJECT
        || pte_to_paddr(*pte) != expected_vmo_paddr) {
        return -1;
    }
    if ((new_flags & PTE_UXN) == 0ULL) {
        mips32_icache_inv_page(vaddr, replacement_paddr);
    } else {
        mips32_sync_user_color(vaddr, replacement_paddr);
    }
    *pte = make_page_entry(replacement_paddr, new_flags);
    mmu_tlb_invalidate_page(as, vaddr);
    vm_quota_materialize(&as->vm, vaddr);
    mapping_frame_release(expected_vmo_paddr, PTE_BACKING_VM_OBJECT);
    return 0;
}

int mmu_user_executable(AddressSpace* as, uintptr_t vaddr) {
    if (!as || !as->pgd || vaddr > MMU_USER_VA_TOP) return 0;
    uint64_t* pte = walk_table(as->pgd, vaddr, 0);
    if (!pte || !(*pte & PTE_VALID) || !(*pte & PTE_USER)) return 0;
    return (*pte & PTE_UXN) == 0ULL;
}

uint64_t mmu_user_page_state(AddressSpace* as, uintptr_t vaddr) {
    if (!as || !as->pgd || vaddr > MMU_USER_VA_TOP
        || vm_address_pin(&as->vm) != NEVA_STATUS_OK) {
        return 0;
    }
    uint64_t irq_state = vm_address_lock(&as->vm);
    uint64_t* pte = walk_table(as->pgd, vaddr, 0);
    uint64_t state = pte && (*pte & PTE_VALID) && (*pte & PTE_USER)
        ? *pte & (PTE_VALID | PTE_USER | PTE_RO | PTE_SW_COW | PTE_BACKING_MASK)
        : 0ULL;
    vm_address_unlock(&as->vm, irq_state);
    vm_address_unpin(&as->vm);
    return state;
}

int mmu_map_kernel_mmio(uintptr_t physical_base, size_t byte_length) {
    (void)physical_base;
    (void)byte_length;
    return 0;
}

int mmu_map_range(AddressSpace* as, uintptr_t vaddr, uintptr_t paddr,
                  size_t num_pages, uint64_t flags) {
    for (size_t i = 0; i < num_pages; i++) {
        int rc = mmu_map_page(as, vaddr + i * MMU_PAGE_SIZE,
                              paddr + i * MMU_PAGE_SIZE, flags);
        if (rc < 0) {
            while (i > 0) {
                i--;
                (void)mmu_unmap_page(as, vaddr + i * MMU_PAGE_SIZE);
            }
            return rc;
        }
    }
    return 0;
}

int mmu_identity_map(AddressSpace* as, uintptr_t start, uintptr_t end,
                     uint64_t flags) {
    uintptr_t vstart = start & ~((uintptr_t)MMU_PAGE_SIZE - 1U);
    uintptr_t vend = (end + MMU_PAGE_SIZE - 1U) & ~((uintptr_t)MMU_PAGE_SIZE - 1U);
    return mmu_map_range(as, vstart, vstart, (vend - vstart) / MMU_PAGE_SIZE, flags);
}

AddressSpace* mmu_create_address_space(void) {
    extern void* kmalloc(size_t size);
    extern void kfree(void* ptr);

    AddressSpace* as = (AddressSpace*)kmalloc(sizeof(AddressSpace));
    if (!as) return NULL;
    vm_address_state_init(&as->vm);

    as->pgd = (uint64_t*)alloc_pgd_table();
    as->pgd_physical = as->pgd ? kernel_to_physical(as->pgd) : 0;
    if (!as->pgd || asid_allocate(as) != NEVA_STATUS_OK) {
        if (as->pgd) pmm_free_page(kernel_to_physical(as->pgd));
        (void)vm_address_begin_destroy(&as->vm);
        (void)vm_address_finish_destroy(&as->vm);
        kfree(as);
        return NULL;
    }
    as->user_base = 0;
    as->user_size = 0;
    return as;
}

NevaStatus mmu_destroy_address_space(AddressSpace* as) {
    if (!as || as == &kernel_as) return NEVA_STATUS_INVALID_ARGUMENT;
    NevaStatus status = vm_address_begin_destroy(&as->vm);
    if (status != NEVA_STATUS_OK) return status;

    if (as->asid != 0) {
        status = asid_retire(as);
        if (status != NEVA_STATUS_OK) return status;
    }

    mmu_destroy_user_mapping(as);
    if (as->pgd) {
        pmm_free_page(kernel_to_physical(as->pgd));
        as->pgd = NULL;
        as->pgd_physical = 0;
    }
    return vm_address_finish_destroy(&as->vm);
}

int mmu_fork_user_mapping(AddressSpace* child, AddressSpace* parent) {
    if (!child || !child->pgd || !parent || !parent->pgd) return -1;
    if (vm_address_pin(&parent->vm) != NEVA_STATUS_OK) return -1;
    if (vm_address_pin(&child->vm) != NEVA_STATUS_OK) {
        vm_address_unpin(&parent->vm);
        return -1;
    }

    mips32_dcache_wbinv_all();

    uint64_t parent_irq_state = vm_address_lock(&parent->vm);
    uint64_t child_irq_state = vm_address_lock(&child->vm);
    int result = -1;
    VmRetainedReservation retained = { 0 };
    if (vm_area_clone_inheritable(&child->vm.areas, &parent->vm.areas)
        != NEVA_STATUS_OK) {
        goto out;
    }

    size_t retained_count = 0;
    for (const VmRetainedPage* page = parent->vm.retained_pages;
         page; page = page->next) {
        if (page->state != VM_PAGE_RETAINED) continue;
        const VmArea* area = vm_area_find(&parent->vm.areas,
                                          page->virtual_address);
        if (area && (area->map_flags & VM_MAP_DONTFORK) == 0) retained_count++;
    }
    if (vm_retained_reserve(retained_count, &retained) != NEVA_STATUS_OK) goto out;

    for (const VmRetainedPage* page = parent->vm.retained_pages;
         page; page = page->next) {
        if (page->state != VM_PAGE_RETAINED) continue;
        const VmArea* area = vm_area_find(&parent->vm.areas,
                                          page->virtual_address);
        if (!area || (area->map_flags & VM_MAP_DONTFORK) != 0) continue;
        if (mmu_prepare_user_tables(child, page->virtual_address,
                                    page->virtual_address + MMU_PAGE_SIZE) < 0) {
            goto out;
        }
        const VmArea* child_area = vm_area_find(&child->vm.areas,
                                                page->virtual_address);
        int committed = area_has_private_commit(child_area);
        if (committed
            && vm_quota_transfer_to_cow(&child->vm, page->virtual_address)
                != NEVA_STATUS_OK) {
            goto out;
        }
        if (vm_failure_test_should_fail(VM_FAILURE_FRAME_REFERENCE)
            || pmm_frame_share(page->physical_address, committed) < 0) {
            if (committed) vm_quota_restore_from_cow(&child->vm, page->virtual_address);
            goto out;
        }
        if (vm_quota_resident_acquire(&child->vm) != NEVA_STATUS_OK) {
            pmm_frame_share_rollback(page->physical_address, committed);
            if (committed) vm_quota_restore_from_cow(&child->vm, page->virtual_address);
            goto out;
        }
        if (vm_retained_publish(&child->vm, &retained, page->virtual_address,
                                page->physical_address) != NEVA_STATUS_OK) {
            vm_quota_resident_release(&child->vm);
            pmm_frame_share_rollback(page->physical_address, committed);
            if (committed) vm_quota_restore_from_cow(&child->vm, page->virtual_address);
            goto out;
        }
    }

    uint32_t* parent_pgd = (uint32_t*)parent->pgd;
    for (uint32_t idx0 = 0; idx0 < MIPS32_PGD_ENTRIES; idx0++) {
        if (parent_pgd[idx0] == 0U) continue;
        uint64_t* l2 = (uint64_t*)physical_to_kernel((uintptr_t)parent_pgd[idx0]);
        for (uint32_t idx1 = 0; idx1 < MMU_PTE_PER_TABLE; idx1++) {
            uint64_t pte = l2[idx1];
            if (!(pte & PTE_VALID) || !(pte & PTE_USER)
                || (pte & PTE_BACKING_MASK) != PTE_BACKING_PRIVATE) {
                continue;
            }
            uintptr_t vaddr = ((uintptr_t)idx0 << MMU_PGD_SHIFT)
                | ((uintptr_t)idx1 << MMU_PTE_SHIFT);
            const VmArea* area = vm_area_find(&parent->vm.areas, vaddr);
            if (!area || (area->map_flags & VM_MAP_DONTFORK) != 0) continue;

            uint64_t flags = pte & ~PTE_OUTPUT_ADDRESS_MASK;
            if ((flags & PTE_SW_COW) == 0 && (flags & PTE_RO) == 0) {
                flags |= PTE_RO | PTE_SW_COW;
            }
            if (vm_failure_test_should_fail(VM_FAILURE_FRAME_REFERENCE)
                || mmu_share_private_page(child, vaddr, pte_to_paddr(pte), flags) < 0) {
                goto out;
            }
        }
    }

    int downgraded = 0;
    for (uint32_t idx0 = 0; idx0 < MIPS32_PGD_ENTRIES; idx0++) {
        if (parent_pgd[idx0] == 0U) continue;
        uint64_t* l2 = (uint64_t*)physical_to_kernel((uintptr_t)parent_pgd[idx0]);
        for (uint32_t idx1 = 0; idx1 < MMU_PTE_PER_TABLE; idx1++) {
            uint64_t pte = l2[idx1];
            if (!(pte & PTE_VALID) || !(pte & PTE_USER)
                || (pte & PTE_BACKING_MASK) != PTE_BACKING_PRIVATE
                || (pte & PTE_RO) != 0) {
                continue;
            }
            uintptr_t vaddr = ((uintptr_t)idx0 << MMU_PGD_SHIFT)
                | ((uintptr_t)idx1 << MMU_PTE_SHIFT);
            const VmArea* area = vm_area_find(&parent->vm.areas, vaddr);
            if (!area || (area->map_flags & VM_MAP_DONTFORK) != 0
                || (area->map_flags & VM_MAP_PRIVATE) == 0
                || (area->prot & VM_PROT_WRITE) == 0) {
                continue;
            }
            l2[idx1] = pte | PTE_RO | PTE_SW_COW;
            downgraded = 1;
        }
    }
    if (downgraded) mmu_tlb_invalidate_address_space(parent);
    result = 0;

out:
    vm_retained_cancel(&retained);
    vm_address_unlock(&child->vm, child_irq_state);
    vm_address_unlock(&parent->vm, parent_irq_state);
    vm_address_unpin(&child->vm);
    vm_address_unpin(&parent->vm);
    vm_area_backing_reap_deferred();
    return result;
}

void mmu_destroy_user_mapping(AddressSpace* as) {
    if (!as || as == &kernel_as || !as->pgd) return;
    if (g_active_space == as) g_mips32_active_pgd = 0U;
    mips32_reset_exec_pc_cache();
    mmu_tlb_invalidate_address_space(as);

    uint32_t* pgd = (uint32_t*)as->pgd;
    for (uint32_t idx0 = 0; idx0 < MIPS32_PGD_ENTRIES; idx0++) {
        if (pgd[idx0] == 0U) continue;
        uint64_t* l2 = (uint64_t*)physical_to_kernel((uintptr_t)pgd[idx0]);
        for (uint32_t idx1 = 0; idx1 < MMU_PTE_PER_TABLE; idx1++) {
            uint64_t pte = l2[idx1];
            if (!(pte & PTE_VALID)) continue;
            if (pte & PTE_USER) {
                uintptr_t paddr = pte_to_paddr(pte);
                uint64_t backing = pte & PTE_BACKING_MASK;
                int account = backing != PTE_BACKING_DEVICE;
                uintptr_t vaddr = ((uintptr_t)idx0 << MMU_PGD_SHIFT)
                    | ((uintptr_t)idx1 << MMU_PTE_SHIFT);
                if (account && backing == PTE_BACKING_PRIVATE) {
                    vm_quota_dematerialize(&as->vm, vaddr);
                }
                l2[idx1] = 0ULL;
                mapping_frame_release(paddr, pte);
                if (account) vm_quota_resident_release(&as->vm);
            }
        }
        pmm_free_page(kernel_to_physical(l2));
        pgd[idx0] = 0U;
    }

    while (as->vm.retained_pages) {
        if (as->vm.retained_pages->state == VM_PAGE_FAULTING) {
            (void)vm_fault_page_cancel_range(
                &as->vm, as->vm.retained_pages->virtual_address,
                as->vm.retained_pages->virtual_address + USER_PAGE_SIZE);
            continue;
        }
        uintptr_t virtual_address = as->vm.retained_pages->virtual_address;
        uintptr_t physical = vm_retained_take(&as->vm, virtual_address);
        if (physical != 0) {
            vm_quota_dematerialize(&as->vm, virtual_address);
            vm_quota_resident_release(&as->vm);
            (void)pmm_frame_mapping_release(physical);
        }
    }
}

void mmu_sync_instruction_page(uintptr_t paddr) {
    mips32_dcache_wbinv_kseg0_page(paddr);
    mips32_icache_inv_all();
}

void mmu_tlb_invalidate_all(void) {
    address_space_arch_invalidate_all();
}

void mmu_tlb_invalidate_page(AddressSpace* as, uintptr_t vaddr) {
    if (!as || as == &kernel_as) return;
    (void)asid_invalidate_page(as, vaddr);
}

void mmu_tlb_invalidate_address_space(AddressSpace* as) {
    if (as && as != &kernel_as) (void)asid_invalidate_space(as);
}

void mmu_enable(AddressSpace* as) {
    (void)as;
}

void mmu_enable_secondary(void) {
}

AddressSpace* mmu_kernel_address_space(void) {
    return &kernel_as;
}

void mmu_activate_address_space(AddressSpace* as) {
    if (!as) as = &kernel_as;
    CpuLocal* cpu = cpulocal_get();
    if (!cpu || asid_activate(as, cpu->cpu_id) != NEVA_STATUS_OK) {
        panic_now("invalid-asid-activation");
    }
    g_active_space = as;
    g_mips32_active_pgd = (as != &kernel_as && as->pgd && as->asid != 0U)
        ? (uint32_t)(uintptr_t)as->pgd
        : 0U;
}

void mmu_init(uintptr_t ram_base, size_t ram_size) {
    BootMemoryMap memory = { .banks = {{ ram_base, ram_size }}, .bank_count = 1 };
    mmu_init_boot_map(&memory);
}

void mmu_init_boot_map(const BootMemoryMap* memory) {
    (void)memory;
    asid_pool_init(&kernel_as);
    vm_area_pool_init();
    kernel_as.pgd = (uint64_t*)alloc_pgd_table();
    kernel_as.pgd_physical = kernel_as.pgd ? kernel_to_physical(kernel_as.pgd) : 0;
    if (!kernel_as.pgd) panic_now("kernel-root-allocation");
    vm_address_state_init(&kernel_as.vm);
    jtlb_invalidate_all_hw();
    g_active_space = &kernel_as;
    if (vm_quota_system_init(pmm_total_count(), pmm_free_count()) != NEVA_STATUS_OK) {
        panic_now("vm-system-reserve");
    }
    LOG_INFO0("MMU: MIPS32 JTLB + 2-level KUSEG initialized.\n");
}

int mmu_verify_kernel_layout(void) {
    return (kernel_as.pgd != NULL && arch_read_stack_pointer() >= KERNEL_IMAGE_BASE)
        ? 0 : -1;
}

void arch_mmu_publish_pte(void) {
    __asm__ volatile("sync" ::: "memory");
}

void arch_dma_clean_range(uintptr_t start, size_t size) {
    if (size == 0) return;
    mips32_probe_cache_geometry();
    uint32_t line = g_dcache_line;
    uintptr_t p = start & ~(uintptr_t)(line - 1U);
    uintptr_t end = start + size;
    while (p < end) {
        __asm__ volatile("cache 0x19, 0(%0)" :: "r"(p) : "memory");
        p += line;
    }
    __asm__ volatile("sync" ::: "memory");
}

void arch_dma_invalidate_range(uintptr_t start, size_t size) {
    if (size == 0) return;
    mips32_probe_cache_geometry();
    uint32_t line = g_dcache_line;
    uintptr_t p = start & ~(uintptr_t)(line - 1U);
    uintptr_t end = start + size;
    while (p < end) {
        __asm__ volatile("cache 0x15, 0(%0)" :: "r"(p) : "memory");
        p += line;
    }
    __asm__ volatile("sync" ::: "memory");
}
