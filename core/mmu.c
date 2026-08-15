//
// Created by cv2 on 21.04.2026.
//
// ARM64 MMU implementation — 4-level page table management.
// Provides identity mapping for kernel, per-process address spaces for user.
// Uses 4 KB granule with 48-bit virtual addresses (4 × 9-bit + 12-bit).
//

#include "mmu.h"
#include "vm.h"
#include "pmm.h"
#include "debug.h"
#include "spinlock.h"
#include "vm_failure.h"
#include "panic.h"
#include <stdint.h>
#include <stddef.h>

// ============================================================================
// MAIR_EL1 Configuration
// ============================================================================

// Attribute encoding for MAIR_EL1 (each attribute is 8 bits):
//   attr[0] = 0x00 → Device-nGnRnE
//   attr[1] = 0xFF → Normal Write-Back Read-Allocate Write-Allocate
//   attr[2] = 0x44 → Normal Non-Cacheable
//   attr[3] = 0xFF → Normal WB (alias for future use)

#define MAIR_EL1_VALUE \
    ((0x00ULL << 0)  |  \
     (0xFFULL << 8)  |  \
     (0x44ULL << 16) |  \
     (0xFFULL << 24))

// ============================================================================
// TCR_EL1 Configuration
// ============================================================================

// 48-bit VA, 4 KB granule, Inner Shareable, Write-Back cacheable walks
// T0SZ=16 (2^48 user VA), T1SZ=16 (kernel VA)
// TG0=4KB, TG1=4KB, IPS=64GB (PA size 36 bits)
#define TCR_EL1_VALUE \
    ((16ULL)          |  /* T0SZ */       \
     (16ULL << 16)    |  /* T1SZ */       \
     (1ULL << 8)      |  /* IRGN0: WB */  \
     (1ULL << 10)     |  /* ORGN0: WB */  \
     (3ULL << 12)     |  /* SH0: Inner */ \
     (1ULL << 24)     |  /* IRGN1: WB */  \
     (1ULL << 26)     |  /* ORGN1: WB */  \
     (3ULL << 28)     |  /* SH1: Inner */ \
     (0ULL << 14)     |  /* TG0: 4KB */   \
     (2ULL << 30)     |  /* TG1: 4KB */   \
     (5ULL << 32))       /* IPS: 64 GB */

#define ID_AA64MMFR1_PAN_SHIFT 20U
#define ID_AA64MMFR1_PAN_MASK  0xFULL
#define SCTLR_EL1_SPAN         (1ULL << 23)

// ============================================================================
// Internal State
// ============================================================================

static AddressSpace kernel_as = { 0 };
static SpinLock g_asid_lock;
static uint16_t next_asid = 1;
static uint32_t asid_generation = 1;

static void ensure_current_asid(AddressSpace* as) {
    if (!as || as == &kernel_as) return;
    uint64_t irq_state = spinlock_acquire_irqsave(&g_asid_lock);
    if (as->asid_generation != asid_generation) {
        if (next_asid == 0 || next_asid > UINT8_MAX) {
            // TCR_EL1.AS=0 selects the architectural 8-bit ASID space. Flush
            // globally before reusing any tag and advance the software epoch.
            mmu_tlb_invalidate_all();
            asid_generation++;
            if (asid_generation == 0) asid_generation = 1;
            next_asid = 1;
        }
        as->asid = next_asid++;
        as->asid_generation = asid_generation;
    }
    spinlock_release(&g_asid_lock);
    spinlock_irq_restore(irq_state);
}

static int enable_pan_if_supported(void) {
    uint64_t mmfr1;
    __asm__ volatile("mrs %0, id_aa64mmfr1_el1" : "=r"(mmfr1));
    if (((mmfr1 >> ID_AA64MMFR1_PAN_SHIFT) & ID_AA64MMFR1_PAN_MASK) == 0) {
        return 0;
    }

    // SPAN=0 makes exceptions from EL0 enter EL1 with PSTATE.PAN set. Set PAN
    // for the current EL1 context as well. The raw encoding keeps the baseline
    // compiler target at ARMv8-A while execution remains feature-gated.
    uint64_t sctlr;
    __asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
    sctlr &= ~SCTLR_EL1_SPAN;
    __asm__ volatile(
        "msr sctlr_el1, %0\n"
        "isb\n"
        ".inst 0xd500419f\n" // msr pan, #1
        "isb\n"
        : : "r"(sctlr) : "memory");
    return 1;
}

// ============================================================================
// Page Table Helpers
// ============================================================================

static inline unsigned int pgd_index(uintptr_t vaddr) {
    return (vaddr >> MMU_PGD_SHIFT) & 0x1FF;
}
static inline unsigned int pud_index(uintptr_t vaddr) {
    return (vaddr >> MMU_PUD_SHIFT) & 0x1FF;
}
static inline unsigned int pmd_index(uintptr_t vaddr) {
    return (vaddr >> MMU_PMD_SHIFT) & 0x1FF;
}
static inline unsigned int pte_index(uintptr_t vaddr) {
    return (vaddr >> MMU_PTE_SHIFT) & 0x1FF;
}

static inline int is_table(uint64_t pte) {
    return (pte & PTE_VALID) && (pte & PTE_TABLE);
}

static inline uintptr_t pte_to_paddr(uint64_t pte) {
    return pte & ((1ULL << 48) - 1) & ~((1ULL << 12) - 1);
}

static inline uint64_t make_table_entry(uintptr_t paddr) {
    return PTE_VALID | PTE_TABLE | paddr;
}

static inline uint64_t make_page_entry(uintptr_t paddr, uint64_t flags) {
    // ARMv8-A spec: level 3 page descriptors MUST have bit[1]=1
    // Without it, the entry is "reserved" and causes a translation fault.
    return flags | paddr | PTE_TABLE;
}

// Allocate a zeroed page table (4 KB = 512 entries)
static uint64_t* alloc_table(void) {
    if (vm_failure_test_should_fail(VM_FAILURE_PAGE_TABLE)) return NULL;
    uintptr_t paddr = pmm_alloc_page();
    if (paddr == 0) return NULL;
    (void)pmm_frame_set_kind(paddr, PMM_FRAME_PAGE_TABLE);

    uint64_t* table = (uint64_t*)paddr;
    for (int i = 0; i < MMU_PTE_PER_TABLE; i++) {
        table[i] = 0;
    }
    return table;
}

// ============================================================================
// Page Table Walking
// ============================================================================

// Walk the 4-level page table. If `alloc` is true, allocate missing levels.
// Returns pointer to the leaf PTE, or NULL on failure.
static uint64_t* walk_table(uint64_t* pgd, uintptr_t vaddr, int alloc) {
    // Level 0: PGD → PUD
    uint64_t pte0 = pgd[pgd_index(vaddr)];
    uint64_t* pud;
    if (is_table(pte0)) {
        pud = (uint64_t*)pte_to_paddr(pte0);
    } else if (pte0 == 0 && alloc) {
        pud = alloc_table();
        if (!pud) return NULL;
        pgd[pgd_index(vaddr)] = make_table_entry((uintptr_t)pud);
    } else {
        return NULL;
    }

    // Level 1: PUD → PMD
    uint64_t pte1 = pud[pud_index(vaddr)];
    uint64_t* pmd;
    if (is_table(pte1)) {
        pmd = (uint64_t*)pte_to_paddr(pte1);
    } else if (pte1 == 0 && alloc) {
        pmd = alloc_table();
        if (!pmd) return NULL;
        pud[pud_index(vaddr)] = make_table_entry((uintptr_t)pmd);
    } else {
        return NULL;
    }

    // Level 2: PMD → PTE table
    uint64_t pte2 = pmd[pmd_index(vaddr)];
    uint64_t* pte_table;
    if (is_table(pte2)) {
        pte_table = (uint64_t*)pte_to_paddr(pte2);
    } else if (pte2 == 0 && alloc) {
        pte_table = alloc_table();
        if (!pte_table) return NULL;
        pmd[pmd_index(vaddr)] = make_table_entry((uintptr_t)pte_table);
    } else {
        return NULL;
    }

    // Level 3: leaf PTE
    return &pte_table[pte_index(vaddr)];
}

// ============================================================================
// Public API: Mapping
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
    if (!area || area->kind == VM_AREA_GUARD || area->prot == VM_PROT_NONE) return 0;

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
                || (flags & PTE_BACKING_MASK) != PTE_BACKING_PRIVATE
                || (area->map_flags & VM_MAP_PRIVATE) == 0)) {
        return 0;
    }

    if (area->kind == VM_AREA_SHM) return backing == PTE_BACKING_SHM;
    if (area->kind == VM_AREA_IPC_WINDOW) return backing == PTE_BACKING_IPC;
    if (area->kind == VM_AREA_DEVICE) return backing == PTE_BACKING_DEVICE;
    if (area->kind == VM_AREA_PAGER || area->kind == VM_AREA_VM_OBJECT) {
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

    int account_resident = (flags & PTE_USER) != 0 && as != &kernel_as;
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
        LOG_WARN0("mmu_map_page: already mapped\n");
        if (account_resident) vm_quota_resident_release(&as->vm);
        return -1;
    }

    if (mapping_frame_acquire(paddr, flags) < 0) {
        if (account_resident) vm_quota_resident_release(&as->vm);
        return -1;
    }

    *pte = make_page_entry(paddr, flags);
    if (account_resident && materialize_commit) {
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
    if ((flags & PTE_BACKING_MASK) != PTE_BACKING_PRIVATE) {
        return -1;
    }
    if (mmu_prepare_user_tables(as, vaddr, vaddr + MMU_PAGE_SIZE) < 0) {
        return -1;
    }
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
    uint64_t old_flags = *pte & ~0x0000FFFFFFFFF000ULL;
    if ((old_flags & PTE_BACKING_MASK) != (flags & PTE_BACKING_MASK)) return -1;
    uint64_t new_pte = make_page_entry(paddr, flags);
    uint64_t memory_type_mask = 7ULL << 2;
    if ((*pte & memory_type_mask) != (new_pte & memory_type_mask)) {
        // Output address is unchanged, but changing the memory type still
        // requires break-before-make.
        *pte = 0;
        mmu_tlb_invalidate_page(as, vaddr);
        *pte = new_pte;
        __asm__ volatile("dsb ishst\nisb" ::: "memory");
    } else {
        *pte = new_pte;
        // Complete permission maintenance before returning to the caller.
        mmu_tlb_invalidate_page(as, vaddr);
    }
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

int mmu_get_cow_page(AddressSpace* as, uintptr_t vaddr,
                     uintptr_t* out_paddr) {
    if (!as || !as->pgd || !out_paddr) return -1;
    uint64_t* pte = walk_table(as->pgd, vaddr, 0);
    if (!pte || !(*pte & PTE_VALID) || !(*pte & PTE_USER)
        || (*pte & PTE_BACKING_MASK) != PTE_BACKING_PRIVATE
        || (*pte & PTE_SW_COW) == 0 || (*pte & PTE_RO) == 0) {
        return -1;
    }
    *out_paddr = pte_to_paddr(*pte);
    return 0;
}

int mmu_resolve_cow_page(AddressSpace* as, uintptr_t vaddr,
                         uintptr_t expected_paddr,
                         uintptr_t replacement_paddr) {
    if (!as || !as->pgd || expected_paddr == 0
        || (expected_paddr & (MMU_PAGE_SIZE - 1)) != 0
        || (replacement_paddr != 0
            && (replacement_paddr & (MMU_PAGE_SIZE - 1)) != 0)) {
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
    uint64_t new_pte = make_page_entry(new_paddr, flags);
    if (replacement_paddr != 0) {
        // Changing the output address requires break-before-make.
        *pte = 0;
        mmu_tlb_invalidate_page(as, vaddr);
        *pte = new_pte;
        __asm__ volatile("dsb ishst\nisb" ::: "memory");
        mapping_frame_release(expected_paddr,
                              PTE_USER_PRIVATE_RO | PTE_SW_COW);
    } else {
        *pte = new_pte;
        mmu_tlb_invalidate_page(as, vaddr);
    }
    return 0;
}

uintptr_t mmu_unmap_page(AddressSpace* as, uintptr_t vaddr) {
    if (!as || !as->pgd) return 0;

    uint64_t* pte = walk_table(as->pgd, vaddr, 0);
    if (!pte || !(*pte & PTE_VALID)) return 0;

    uintptr_t paddr = pte_to_paddr(*pte);
    uint64_t flags = *pte & ~0x0000FFFFFFFFF000ULL;
    int account_resident = (flags & PTE_USER) != 0 && as != &kernel_as;
    if (account_resident) vm_quota_dematerialize(&as->vm, vaddr);
    *pte = 0;
    // A frame may become reusable only after every participating CPU has
    // discarded this address-space-qualified translation.
    mmu_tlb_invalidate_page(as, vaddr);
    mapping_frame_release(paddr, flags);
    if (account_resident) vm_quota_resident_release(&as->vm);
    return paddr;
}

int mmu_prepare_user_tables(AddressSpace* as, uintptr_t start, uintptr_t end) {
    if (!as || !as->pgd || start >= end || end > USER_STACK_TOP) return -1;
    uintptr_t va = start;
    while (va < end) {
        if (!walk_table(as->pgd, va, 1)) return -1;
        uintptr_t next = ((va >> MMU_PMD_SHIFT) + 1) << MMU_PMD_SHIFT;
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
    *pte = make_page_entry(paddr, flags);
    // The inaccessible interval may have produced a cached translation fault.
    // Complete an ASID-qualified invalidation before returning to EL0.
    mmu_tlb_invalidate_page(as, vaddr);
    return 0;
}

static int table_is_empty(const uint64_t* table) {
    for (int i = 0; i < MMU_PTE_PER_TABLE; i++) {
        if (table[i] != 0) return 0;
    }
    return 1;
}

void mmu_prune_empty_user_tables(AddressSpace* as, uintptr_t start,
                                 uintptr_t end) {
    if (!as || as == &kernel_as || !as->pgd || start >= end
        || end > USER_STACK_TOP) {
        return;
    }

    uintptr_t va = start & ~((uintptr_t)MMU_PAGE_SIZE - 1);
    while (va < end) {
        unsigned int pgd_i = pgd_index(va);
        uint64_t* pud = is_table(as->pgd[pgd_i])
            ? (uint64_t*)pte_to_paddr(as->pgd[pgd_i]) : NULL;
        unsigned int pud_i = pud_index(va);
        uint64_t* pmd = pud && is_table(pud[pud_i])
            ? (uint64_t*)pte_to_paddr(pud[pud_i]) : NULL;
        unsigned int pmd_i = pmd_index(va);
        uint64_t* pte_table = pmd && is_table(pmd[pmd_i])
            ? (uint64_t*)pte_to_paddr(pmd[pmd_i]) : NULL;

        if (pte_table && table_is_empty(pte_table)) {
            pmd[pmd_i] = 0;
            pmm_free_page((uintptr_t)pte_table);
        }
        if (pmd && table_is_empty(pmd)) {
            pud[pud_i] = 0;
            pmm_free_page((uintptr_t)pmd);
        }
        if (pud && table_is_empty(pud)
            && as->pgd[pgd_i] != kernel_as.pgd[pgd_i]) {
            as->pgd[pgd_i] = 0;
            pmm_free_page((uintptr_t)pud);
        }

        uintptr_t next = ((va >> MMU_PMD_SHIFT) + 1) << MMU_PMD_SHIFT;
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

int mmu_translate_user(AddressSpace* as, uintptr_t vaddr, int write_access,
                       uintptr_t* out_paddr) {
    if (!as || !as->pgd || !out_paddr) return -1;
    if (vaddr > MMU_USER_VA_TOP) return -1;

    uint64_t* pte = walk_table(as->pgd, vaddr, 0);
    if (!pte || !(*pte & PTE_VALID) || !(*pte & PTE_USER)) return -1;
    if (write_access && (*pte & PTE_RO)) return -1;

    uintptr_t page_offset = vaddr & (MMU_PAGE_SIZE - 1);
    *out_paddr = pte_to_paddr(*pte) + page_offset;
    return 0;
}

int mmu_user_executable(AddressSpace* as, uintptr_t vaddr) {
    if (!as || !as->pgd || vaddr > MMU_USER_VA_TOP) return 0;

    uint64_t* pte = walk_table(as->pgd, vaddr, 0);
    if (!pte || !(*pte & PTE_VALID) || !(*pte & PTE_USER)) return 0;
    return (*pte & PTE_UXN) == 0;
}

uint64_t mmu_user_page_state(AddressSpace* as, uintptr_t vaddr) {
    if (!as || !as->pgd || vaddr > MMU_USER_VA_TOP
        || vm_address_pin(&as->vm) != NEVA_STATUS_OK) {
        return 0;
    }
    uint64_t irq_state = vm_address_lock(&as->vm);
    uint64_t* pte = walk_table(as->pgd, vaddr, 0);
    uint64_t state = pte && (*pte & PTE_VALID) && (*pte & PTE_USER)
        ? *pte & (PTE_VALID | PTE_USER | PTE_RO | PTE_SW_COW
                  | PTE_BACKING_MASK) : 0;
    vm_address_unlock(&as->vm, irq_state);
    vm_address_unpin(&as->vm);
    return state;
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

int mmu_identity_map(AddressSpace* as, uintptr_t start, uintptr_t end, uint64_t flags) {
    uintptr_t vstart = start & ~((uintptr_t)MMU_PAGE_SIZE - 1);
    uintptr_t vend   = (end + MMU_PAGE_SIZE - 1) & ~((uintptr_t)MMU_PAGE_SIZE - 1);
    size_t num_pages = (vend - vstart) / MMU_PAGE_SIZE;

    return mmu_map_range(as, vstart, vstart, num_pages, flags);
}

// ============================================================================
// Address Space Management
// ============================================================================

AddressSpace* mmu_create_address_space(void) {
    extern void* kmalloc(size_t size);

    AddressSpace* as = (AddressSpace*)kmalloc(sizeof(AddressSpace));
    if (!as) return NULL;
    vm_address_state_init(&as->vm);

    as->pgd = alloc_table();
    if (!as->pgd) {
        extern void kfree(void* ptr);
        (void)vm_address_begin_destroy(&as->vm);
        (void)vm_address_finish_destroy(&as->vm);
        kfree(as);
        return NULL;
    }

    as->asid = 0;
    as->user_base = 0;
    as->user_size = 0;
    as->asid_generation = 0;

    return as;
}

int mmu_copy_kernel_mapping(AddressSpace* dest) {
    if (!dest || !dest->pgd) return -1;

    AddressSpace* kern = mmu_kernel_address_space();

    // Deep-copy PGD[0] page tables, filtering to keep only kernel entries
    // (those without PTE_USER bit).  This ensures user mappings from one
    // process don't leak into another.

    for (int i = 0; i < MMU_PTE_PER_TABLE; i++) {
        uint64_t entry = kern->pgd[i];
        if (!is_table(entry)) continue;

        if (i == 0) {
            // PGD[0] covers 0x0000000000000000 – 0x0000007FFFFFFFFF.
            // Deep-copy the page table chain so user mappings are isolated.
            // Keep only kernel entries (device MMIO + kernel RAM).
            uint64_t* kern_pud = (uint64_t*)pte_to_paddr(entry);
            uint64_t* new_pud = alloc_table();
            if (!new_pud) return -1;
            dest->pgd[i] = make_table_entry((uintptr_t)new_pud);

            for (int j = 0; j < MMU_PTE_PER_TABLE; j++) {
                if (!is_table(kern_pud[j])) {
                    new_pud[j] = 0;
                    continue;
                }

                uint64_t* kern_pmd = (uint64_t*)pte_to_paddr(kern_pud[j]);
                uint64_t* new_pmd = alloc_table();
                if (!new_pmd) {
                    mmu_destroy_user_mapping(dest);
                    return -1;
                }
                new_pud[j] = make_table_entry((uintptr_t)new_pmd);
                int pmd_has_entries = 0;

                for (int k = 0; k < MMU_PTE_PER_TABLE; k++) {
                    if (!is_table(kern_pmd[k])) {
                        new_pmd[k] = 0;
                        continue;
                    }

                    uint64_t* kern_pte = (uint64_t*)pte_to_paddr(kern_pmd[k]);
                    uint64_t* new_pte = alloc_table();
                    if (!new_pte) {
                        mmu_destroy_user_mapping(dest);
                        return -1;
                    }
                    new_pmd[k] = make_table_entry((uintptr_t)new_pte);
                    int pte_has_entries = 0;

                    for (int l = 0; l < MMU_PTE_PER_TABLE; l++) {
                        if (!(kern_pte[l] & PTE_VALID)) {
                            new_pte[l] = 0;
                            continue;
                        }
                        // Keep kernel entries (no PTE_USER); skip user entries
                        if (!(kern_pte[l] & PTE_USER)) {
                            if (!(kern_pte[l] & PTE_UXN)) {
                                LOG_ERROR0("MMU: kernel mapping is executable at EL0\n");
                                mmu_destroy_user_mapping(dest);
                                return -1;
                            }
                            new_pte[l] = kern_pte[l];
                            pte_has_entries = 1;
                        } else {
                            new_pte[l] = 0;
                        }
                    }
                    if (pte_has_entries) {
                        new_pmd[k] = make_table_entry((uintptr_t)new_pte);
                        pmd_has_entries = 1;
                    } else {
                        // No entries — free the empty PTE table
                        pmm_free_page((uintptr_t)new_pte);
                        new_pmd[k] = 0;
                    }
                }
                if (pmd_has_entries) {
                    new_pud[j] = make_table_entry((uintptr_t)new_pmd);
                } else {
                    pmm_free_page((uintptr_t)new_pmd);
                    new_pud[j] = 0;
                }
            }
        } else {
            // PGD[1+] — pure kernel, share directly
            dest->pgd[i] = entry;
        }
    }
    return 0;
}

NevaStatus mmu_destroy_address_space(AddressSpace* as) {
    if (!as || as == &kernel_as) return NEVA_STATUS_INVALID_ARGUMENT;
    NevaStatus status = vm_address_begin_destroy(&as->vm);
    if (status != NEVA_STATUS_OK) return status;

    // Destruction exclusion must precede both data-frame and page-table reuse.
    mmu_destroy_user_mapping(as);
    if (as->pgd) {
        pmm_free_page((uintptr_t)as->pgd);
        as->pgd = NULL;
    }
    return vm_address_finish_destroy(&as->vm);
}

// ============================================================================
// Fork: transactionally share inheritable private pages with COW
// ============================================================================

// Build the complete child mapping and acquire every frame reference before
// changing parent permissions. The child is unpublished, so a failure can be
// rolled back by destroying it while the parent's PTEs remain byte-identical.
int mmu_fork_user_mapping(AddressSpace* child, AddressSpace* parent) {
    if (!child || !child->pgd || !parent || !parent->pgd) return -1;
    if (vm_address_pin(&parent->vm) != NEVA_STATUS_OK) return -1;
    if (vm_address_pin(&child->vm) != NEVA_STATUS_OK) {
        vm_address_unpin(&parent->vm);
        return -1;
    }

    // The child is unpublished, so parent-before-child is a one-way lock order.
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
        if (area && (area->map_flags & VM_MAP_DONTFORK) == 0) {
            retained_count++;
        }
    }
    if (vm_retained_reserve(retained_count, &retained) != NEVA_STATUS_OK) {
        goto out;
    }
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
        const VmArea* child_area = vm_area_find(
            &child->vm.areas, page->virtual_address);
        int committed = area_has_private_commit(child_area);
        if (committed
            && vm_quota_transfer_to_cow(
                &child->vm, page->virtual_address) != NEVA_STATUS_OK) {
            goto out;
        }
        if (vm_failure_test_should_fail(VM_FAILURE_FRAME_REFERENCE)
            || pmm_frame_share(page->physical_address, committed) < 0) {
            if (committed) {
                vm_quota_restore_from_cow(&child->vm,
                                          page->virtual_address);
            }
            goto out;
        }
        if (vm_quota_resident_acquire(&child->vm) != NEVA_STATUS_OK) {
            pmm_frame_share_rollback(page->physical_address, committed);
            if (committed) {
                vm_quota_restore_from_cow(&child->vm,
                                          page->virtual_address);
            }
            goto out;
        }
        if (vm_retained_publish(&child->vm, &retained,
                                page->virtual_address,
                                page->physical_address)
            != NEVA_STATUS_OK) {
            vm_quota_resident_release(&child->vm);
            pmm_frame_share_rollback(page->physical_address, committed);
            if (committed) {
                vm_quota_restore_from_cow(&child->vm,
                                          page->virtual_address);
            }
            goto out;
        }
    }

    for (int pgd_i = 0; pgd_i < MMU_PTE_PER_TABLE; pgd_i++) {
        uint64_t pgd_entry = parent->pgd[pgd_i];
        if (!is_table(pgd_entry)) continue;

        uint64_t* pud = (uint64_t*)pte_to_paddr(pgd_entry);
        for (int pud_i = 0; pud_i < MMU_PTE_PER_TABLE; pud_i++) {
            if (!is_table(pud[pud_i])) continue;
            uint64_t* pmd = (uint64_t*)pte_to_paddr(pud[pud_i]);

            for (int pmd_i = 0; pmd_i < MMU_PTE_PER_TABLE; pmd_i++) {
                if (!is_table(pmd[pmd_i])) continue;
                uint64_t* pte_table = (uint64_t*)pte_to_paddr(pmd[pmd_i]);

                for (int pte_i = 0; pte_i < MMU_PTE_PER_TABLE; pte_i++) {
                    uint64_t pte = pte_table[pte_i];
                    if (!(pte & PTE_VALID)) continue;
                    if (!(pte & PTE_USER)) continue;  // Skip kernel entries
                    // External mappings are reconstructed by their owning
                    // subsystem. Fork must not duplicate SHM, IPC, or device
                    // frames as anonymous private memory.
                    if ((pte & PTE_BACKING_MASK) != PTE_BACKING_PRIVATE) {
                        continue;
                    }

                    // Reconstruct virtual address
                    uintptr_t vaddr = ((uintptr_t)pgd_i << MMU_PGD_SHIFT) |
                                      ((uintptr_t)pud_i << MMU_PUD_SHIFT) |
                                      ((uintptr_t)pmd_i << MMU_PMD_SHIFT) |
                                      ((uintptr_t)pte_i << MMU_PTE_SHIFT);
                    const VmArea* area = vm_area_find(&parent->vm.areas, vaddr);
                    if (!area || (area->map_flags & VM_MAP_DONTFORK) != 0) {
                        continue;
                    }

                    uint64_t flags = pte & ~PTE_OUTPUT_ADDRESS_MASK;
                    uintptr_t src_paddr = pte_to_paddr(pte);
                    if ((flags & PTE_SW_COW) == 0
                        && (flags & PTE_RO) == 0) {
                        flags |= PTE_RO | PTE_SW_COW;
                    }
                    if (vm_failure_test_should_fail(
                            VM_FAILURE_FRAME_REFERENCE)
                        || mmu_share_private_page(child, vaddr, src_paddr,
                                                  flags) < 0) {
                        goto out;
                    }
                }
            }
        }
    }

    // Every child PTE and retained frame is now prepared. Downgrading parent
    // writable leaves is allocation-free and cannot fail under the held lock.
    for (int pgd_i = 0; pgd_i < MMU_PTE_PER_TABLE; pgd_i++) {
        uint64_t pgd_entry = parent->pgd[pgd_i];
        if (!is_table(pgd_entry)) continue;
        uint64_t* pud = (uint64_t*)pte_to_paddr(pgd_entry);
        for (int pud_i = 0; pud_i < MMU_PTE_PER_TABLE; pud_i++) {
            if (!is_table(pud[pud_i])) continue;
            uint64_t* pmd = (uint64_t*)pte_to_paddr(pud[pud_i]);
            for (int pmd_i = 0; pmd_i < MMU_PTE_PER_TABLE; pmd_i++) {
                if (!is_table(pmd[pmd_i])) continue;
                uint64_t* pte_table = (uint64_t*)pte_to_paddr(pmd[pmd_i]);
                for (int pte_i = 0; pte_i < MMU_PTE_PER_TABLE; pte_i++) {
                    uint64_t pte = pte_table[pte_i];
                    if (!(pte & PTE_VALID) || !(pte & PTE_USER)
                        || (pte & PTE_BACKING_MASK) != PTE_BACKING_PRIVATE
                        || (pte & PTE_RO) != 0) {
                        continue;
                    }
                    uintptr_t vaddr = ((uintptr_t)pgd_i << MMU_PGD_SHIFT)
                        | ((uintptr_t)pud_i << MMU_PUD_SHIFT)
                        | ((uintptr_t)pmd_i << MMU_PMD_SHIFT)
                        | ((uintptr_t)pte_i << MMU_PTE_SHIFT);
                    const VmArea* area = vm_area_find(&parent->vm.areas,
                                                      vaddr);
                    if (!area || (area->map_flags & VM_MAP_DONTFORK) != 0
                        || (area->map_flags & VM_MAP_PRIVATE) == 0
                        || (area->prot & VM_PROT_WRITE) == 0) {
                        continue;
                    }
                    pte_table[pte_i] = pte | PTE_RO | PTE_SW_COW;
                    mmu_tlb_invalidate_page(parent, vaddr);
                }
            }
        }
    }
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

// Free user-mapped physical pages in the lower half of the address space.
//
// Because PGD[0] can be shared with the kernel (both kernel RAM at 0x40000000
// and user code at 0x10000 fall in the same 512 GB region), the PUD/PMD/PTE
// tables under PGD[0] may be shared. We must NOT free shared tables. Instead,
// walk them and identify user mappings by PTE_USER; user stacks live above the
// kernel RAM base, so a virtual-address cutoff is not a valid ownership test.
//
// For PGD entries that are NOT shared (user-only), we free the entire subtree.
void mmu_destroy_user_mapping(AddressSpace* as) {
    if (!as || !as->pgd) return;

    // Every caller has already detached this single-threaded address space
    // from all CPUs. Invalidate its ASID once before clearing entries; with no
    // active TTBR0 reference, no CPU can refill a translation afterward.
    mmu_tlb_invalidate_address_space(as);

    AddressSpace* kern = mmu_kernel_address_space();
    for (int pgd_i = 0; pgd_i < MMU_PTE_PER_TABLE; pgd_i++) {
        uint64_t pgd_entry = as->pgd[pgd_i];
        if (!is_table(pgd_entry)) continue;

        int shared = (pgd_entry == kern->pgd[pgd_i]);

        uint64_t* pud = (uint64_t*)pte_to_paddr(pgd_entry);

        for (int pud_i = 0; pud_i < MMU_PTE_PER_TABLE; pud_i++) {
            if (!is_table(pud[pud_i])) continue;
            uint64_t* pmd = (uint64_t*)pte_to_paddr(pud[pud_i]);

            for (int pmd_i = 0; pmd_i < MMU_PTE_PER_TABLE; pmd_i++) {
                if (!is_table(pmd[pmd_i])) continue;
                uint64_t* pte_table = (uint64_t*)pte_to_paddr(pmd[pmd_i]);

                for (int pte_i = 0; pte_i < MMU_PTE_PER_TABLE; pte_i++) {
                    if (!(pte_table[pte_i] & PTE_VALID)) continue;

                    if (pte_table[pte_i] & PTE_USER) {
                        uintptr_t paddr = pte_to_paddr(pte_table[pte_i]);
                        uint64_t pte = pte_table[pte_i];
                        uintptr_t vaddr = ((uintptr_t)pgd_i << MMU_PGD_SHIFT)
                            | ((uintptr_t)pud_i << MMU_PUD_SHIFT)
                            | ((uintptr_t)pmd_i << MMU_PMD_SHIFT)
                            | ((uintptr_t)pte_i << MMU_PTE_SHIFT);
                        vm_quota_dematerialize(&as->vm, vaddr);
                        pte_table[pte_i] = 0; // Clear the entry
                        mapping_frame_release(paddr, pte);
                        vm_quota_resident_release(&as->vm);
                    }
                }

                // For non-shared subtrees, free the PTE table page
                if (!shared) pmm_free_page((uintptr_t)pte_table);
            }
            if (!shared) pmm_free_page((uintptr_t)pmd);
        }
        if (!shared) {
            pmm_free_page((uintptr_t)pud);
            as->pgd[pgd_i] = 0;
        }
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

// ============================================================================
// TLB Maintenance
// ============================================================================

void mmu_sync_instruction_page(uintptr_t paddr) {
    uint64_t ctr = 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    uintptr_t data_line_bytes = 4ULL << ((ctr >> 16) & 0xFULL);
    uintptr_t instruction_line_bytes = 4ULL << (ctr & 0xFULL);
    uintptr_t end = paddr + MMU_PAGE_SIZE;
    uintptr_t line = paddr & ~(data_line_bytes - 1U);
    for (; line < end; line += data_line_bytes) {
        __asm__ volatile("dc cvau, %0" : : "r"(line) : "memory");
    }
    __asm__ volatile("dsb ish" ::: "memory");
    line = paddr & ~(instruction_line_bytes - 1U);
    for (; line < end; line += instruction_line_bytes) {
        __asm__ volatile("ic ivau, %0" : : "r"(line) : "memory");
    }
    __asm__ volatile("dsb ish\n\tisb" ::: "memory");
}

void mmu_tlb_invalidate_all(void) {
    __asm__ volatile(
        "dsb ishst\n"
        "tlbi vmalle1is\n"   // Invalidate all non-global TLB entries (EL1, inner shareable)
        "dsb ish\n"          // Data Synchronization Barrier (inner shareable)
        "isb\n"              // Instruction Synchronization Barrier
    ::: "memory");
}

void mmu_tlb_invalidate_page(AddressSpace* as, uintptr_t vaddr) {
    if (!as) return;
    if (as == &kernel_as) {
        uint64_t val = (vaddr >> MMU_PAGE_SHIFT) & 0xFFFFFFFFFFFFULL;
        __asm__ volatile(
            "dsb ishst\n"
            "tlbi vaae1is, %0\n"
            "dsb ish\n"
            "isb\n"
            : : "r"(val) : "memory");
        return;
    }

    uint64_t irq_state = spinlock_acquire_irqsave(&g_asid_lock);
    if (as->asid != 0 && as->asid_generation == asid_generation) {
        uint64_t val = ((as->asid & UINT8_MAX) << 48)
            | ((vaddr >> MMU_PAGE_SHIFT) & 0xFFFFFFFFFFFFULL);
        __asm__ volatile(
            "dsb ishst\n"
            "tlbi vae1is, %0\n"
            "dsb ish\n"
            "isb\n"
            : : "r"(val) : "memory");
    }
    spinlock_release(&g_asid_lock);
    spinlock_irq_restore(irq_state);
}

void mmu_tlb_invalidate_address_space(AddressSpace* as) {
    if (!as || as == &kernel_as) return;
    uint64_t irq_state = spinlock_acquire_irqsave(&g_asid_lock);
    if (as->asid != 0 && as->asid_generation == asid_generation) {
        uint64_t val = (as->asid & UINT8_MAX) << 48;
        __asm__ volatile(
            "dsb ishst\n"
            "tlbi aside1is, %0\n"
            "dsb ish\n"
            "isb\n"
            : : "r"(val) : "memory");
    }
    spinlock_release(&g_asid_lock);
    spinlock_irq_restore(irq_state);
}

// ============================================================================
// MMU Enable
// ============================================================================

void mmu_enable(AddressSpace* as) {
    if (!as || !as->pgd) return;

    uint64_t mair  = MAIR_EL1_VALUE;
    uint64_t tcr   = TCR_EL1_VALUE;
    uint64_t ttbr0 = ((uint64_t)as->asid << 48) | (uintptr_t)as->pgd;
    uint64_t ttbr1 = ((uint64_t)as->asid << 48) | (uintptr_t)as->pgd;

    // All MMU configuration in a single asm block to prevent the compiler
    // from inserting memory accesses between system register writes.
    uint64_t sctlr;
    __asm__ volatile(
        // 1. Configure memory attributes
        "msr mair_el1, %[mair]\n"
        "isb\n"
        // 2. Configure translation control
        "msr tcr_el1, %[tcr]\n"
        "isb\n"
        // 3. Set page table roots
        "msr ttbr0_el1, %[ttbr0]\n"
        "isb\n"
        "msr ttbr1_el1, %[ttbr1]\n"
        "isb\n"
        // 4. Flush stale TLB entries
        "tlbi vmalle1is\n"
        "dsb ish\n"
        "isb\n"
        // 5. Enable MMU + caches (read-modify-write to preserve SPAN etc.)
        "mrs %[sctlr], sctlr_el1\n"
        "orr %[sctlr], %[sctlr], %[mmu_bits]\n"
        "msr sctlr_el1, %[sctlr]\n"
        "isb\n"
        : [sctlr] "=r"(sctlr)
        : [mair] "r"(mair), [tcr] "r"(tcr),
          [ttbr0] "r"(ttbr0), [ttbr1] "r"(ttbr1),
          [mmu_bits] "r"((uint64_t)((1ULL << 0) | (1ULL << 2) | (1ULL << 12)))
        : "memory"
    );
    if (enable_pan_if_supported()) {
        LOG_INFO0("MMU: PAN enabled.\n");
    } else {
        LOG_WARN0("MMU: PAN unavailable on this CPU.\n");
    }
}

// Enable MMU on a secondary CPU using the shared kernel page tables.
// Called after PSCI secondary CPU entry, with MMU still off.
void mmu_enable_secondary(void) {
    AddressSpace* as = &kernel_as;
    uint64_t mair  = MAIR_EL1_VALUE;
    uint64_t tcr   = TCR_EL1_VALUE;
    uint64_t ttbr0 = ((uint64_t)as->asid << 48) | (uintptr_t)as->pgd;
    uint64_t ttbr1 = ((uint64_t)as->asid << 48) | (uintptr_t)as->pgd;

    uint64_t sctlr;
    __asm__ volatile(
        "msr mair_el1, %[mair]\n"
        "isb\n"
        "msr tcr_el1, %[tcr]\n"
        "isb\n"
        "msr ttbr0_el1, %[ttbr0]\n"
        "isb\n"
        "msr ttbr1_el1, %[ttbr1]\n"
        "isb\n"
        "tlbi vmalle1is\n"
        "dsb ish\n"
        "isb\n"
        "mrs %[sctlr], sctlr_el1\n"
        "orr %[sctlr], %[sctlr], %[mmu_bits]\n"
        "msr sctlr_el1, %[sctlr]\n"
        "isb\n"
        : [sctlr] "=r"(sctlr)
        : [mair] "r"(mair), [tcr] "r"(tcr),
          [ttbr0] "r"(ttbr0), [ttbr1] "r"(ttbr1),
          [mmu_bits] "r"((uint64_t)((1ULL << 0) | (1ULL << 2) | (1ULL << 12)))
        : "memory"
    );
    (void)enable_pan_if_supported();
}

AddressSpace* mmu_kernel_address_space(void) {
    return &kernel_as;
}

void mmu_activate_address_space(AddressSpace* as) {
    if (!as) as = &kernel_as;
    ensure_current_asid(as);
    uint64_t ttbr0 = ((as->asid & UINT8_MAX) << 48) | (uintptr_t)as->pgd;
    __asm__ volatile(
        "dsb ish\n"
        "msr ttbr0_el1, %0\n"
        "isb\n"
        : : "r"(ttbr0) : "memory"
    );
}

// ============================================================================
// Initialization
// ============================================================================

void mmu_init(uintptr_t ram_base, size_t ram_size) {
    spinlock_init(&g_asid_lock);
    vm_area_pool_init();
    next_asid = 1;
    asid_generation = 1;
    // Allocate the kernel PGD
    kernel_as.pgd = alloc_table();
    if (!kernel_as.pgd) {
        LOG_ERROR0("MMU: Failed to allocate kernel PGD.\n");
        return;
    }

    kernel_as.asid = 0;
    kernel_as.user_base = 0;
    kernel_as.user_size = 0;
    kernel_as.asid_generation = asid_generation;
    vm_address_state_init(&kernel_as.vm);

    // Map RAM writable and execute-never first, then grant execute only to text.
    // All permissions are final before the first EL0 address space is created.
    mmu_identity_map(&kernel_as, ram_base, ram_base + ram_size, PTE_KERNEL_RW);

    // Harden: remap kernel .text as read-only + executable, .rodata as read-only.
    extern char __text_end[];
    extern char __rodata_end[];
    uintptr_t text_end_page = ((uintptr_t)__text_end + 0xFFFULL) & ~0xFFFULL;
    uintptr_t rodata_end_page = ((uintptr_t)__rodata_end + 0xFFFULL) & ~0xFFFULL;

    if (text_end_page > ram_base) {
        for (uintptr_t va = ram_base; va < text_end_page; va += MMU_PAGE_SIZE) {
            mmu_remap_page(&kernel_as, va, PTE_KERNEL_RX);
        }
    }
    if (rodata_end_page > text_end_page) {
        for (uintptr_t va = text_end_page; va < rodata_end_page; va += MMU_PAGE_SIZE) {
            mmu_remap_page(&kernel_as, va, PTE_KERNEL_RO);
        }
    }

    // Map device MMIO regions with device attributes (kernel-only).
    // UART0: 0x09000000
    mmu_identity_map(&kernel_as, 0x09000000UL, 0x09001000UL, PTE_DEVICE);
    // GICv3 Distributor: 0x08000000
    mmu_identity_map(&kernel_as, 0x08000000UL, 0x08010000UL, PTE_DEVICE);
    // GICv3 Redistributor: enough frames for the supported eight CPUs.
    mmu_identity_map(&kernel_as, 0x080A0000UL, 0x081A0000UL, PTE_DEVICE);
    // Virtio-MMIO: 0x0A000000 (transports 0-31, 16KB)
    mmu_identity_map(&kernel_as, 0x0A000000UL, 0x0A004000UL, PTE_DEVICE);

    if (vm_quota_system_init(pmm_total_count(), pmm_free_count())
        != NEVA_STATUS_OK) {
        panic_now("vm-system-reserve");
    }

    LOG_INFO0("MMU: Kernel page tables created.\n");
    LOG_INFO_U("  RAM identity-mapped bytes: ", ram_size);

    // Enable the MMU
    mmu_enable(&kernel_as);

    LOG_INFO0("MMU: Enabled (identity mapping, caches on).\n");
}
