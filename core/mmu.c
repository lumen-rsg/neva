//
// Created by cv2 on 21.04.2026.
//
// ARM64 MMU implementation — 4-level page table management.
// Provides a shared high kernel root and private low process address spaces.
// Uses 4 KB granule with 48-bit virtual addresses (4 × 9-bit + 12-bit).
//

#include "mmu.h"
#include "arch_mmu.h"
#include "physical_access.h"
#include "kernel_address.h"
#include "kernel_platform.h"
#include "platform_device.h"
#if NEVA_USB_PROBE || NEVA_USB_SERVICE
#include "usb_transport.h"
#endif
#include "fault_access.h"
#include "asid.h"
#include "address_space_arch.h"
#include "vm.h"
#include "pmm.h"
#include "debug.h"
#include "spinlock.h"
#include "vm_failure.h"
#include "vm_object.h"
#include "panic.h"
#include <stdint.h>
#include <stddef.h>

#define MMU_PUD_SIZE (1ULL << MMU_PUD_SHIFT) // 1 GiB block
#define MMU_PMD_SIZE (1ULL << MMU_PMD_SHIFT) // 2 MiB block

// ============================================================================
// Internal State
// ============================================================================

static AddressSpace kernel_as = { 0 }; // Empty TTBR0 for idle/kernel threads.
static AddressSpace kernel_mappings = { 0 }; // Shared TTBR1, never process-owned.
static struct {
    _Alignas(64) SpinLock lock;
} g_kernel_mmu_lock_state = { 0 };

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

static inline int is_block(uint64_t pte) {
    return (pte & PTE_VALID) && !(pte & PTE_TABLE);
}

static inline uintptr_t pte_to_paddr(uint64_t pte) {
    return pte & ((1ULL << 48) - 1) & ~((1ULL << 12) - 1);
}

static inline uintptr_t block_2m_to_paddr(uint64_t pte, uintptr_t vaddr) {
    uintptr_t mask = MMU_PMD_SIZE - 1ULL;
    return (pte_to_paddr(pte) & ~mask)
        | (vaddr & mask & ~((uintptr_t)MMU_PAGE_SIZE - 1U));
}

static inline uint64_t make_table_entry(uintptr_t paddr) {
    return PTE_VALID | PTE_TABLE | paddr;
}

static inline uint64_t make_block_entry(uintptr_t paddr, uint64_t flags) {
    // ARMv8-A spec: L1 (1 GiB) and L2 (2 MiB) block descriptors have bit[1]=0.
    return (flags & ~PTE_TABLE) | paddr;
}

static inline uint64_t make_page_entry(uintptr_t paddr, uint64_t flags) {
    // ARMv8-A spec: level 3 page descriptors MUST have bit[1]=1.
    return flags | paddr | PTE_TABLE;
}

// Allocate a zeroed page table (4 KB = 512 entries)
static uint64_t* alloc_table(void) {
    if (vm_failure_test_should_fail(VM_FAILURE_PAGE_TABLE)) return NULL;
    uintptr_t paddr = pmm_alloc_page();
    if (paddr == 0) return NULL;
    (void)pmm_frame_set_kind(paddr, PMM_FRAME_PAGE_TABLE);

    uint64_t* table = physical_to_kernel(paddr);
    for (int i = 0; i < MMU_PTE_PER_TABLE; i++) {
        table[i] = 0;
    }
    return table;
}

// ============================================================================
// Page Table Walking & 2 MiB Block Splitting
// ============================================================================

static uint64_t* walk_pmd_entry(uint64_t* pgd, uintptr_t vaddr, int alloc) {
    uint64_t pte0 = pgd[pgd_index(vaddr)];
    uint64_t* pud;
    if (is_table(pte0)) {
        pud = physical_to_kernel(pte_to_paddr(pte0));
    } else if (pte0 == 0 && alloc) {
        pud = alloc_table();
        if (!pud) return NULL;
        pgd[pgd_index(vaddr)] = make_table_entry(kernel_to_physical(pud));
    } else {
        return NULL;
    }

    uint64_t pte1 = pud[pud_index(vaddr)];
    uint64_t* pmd;
    if (is_table(pte1)) {
        pmd = physical_to_kernel(pte_to_paddr(pte1));
    } else if (pte1 == 0 && alloc) {
        pmd = alloc_table();
        if (!pmd) return NULL;
        pud[pud_index(vaddr)] = make_table_entry(kernel_to_physical(pmd));
    } else {
        return NULL;
    }

    return &pmd[pmd_index(vaddr)];
}

static uint64_t* walk_l3_table(uint64_t* pgd, uintptr_t vaddr, int alloc) {
    uint64_t* pmd_entry = walk_pmd_entry(pgd, vaddr, alloc);
    if (!pmd_entry) return NULL;
    uint64_t pte2 = *pmd_entry;
    if (is_table(pte2)) {
        return physical_to_kernel(pte_to_paddr(pte2));
    }
    if (pte2 == 0 && alloc) {
        uint64_t* pte_table = alloc_table();
        if (!pte_table) return NULL;
        *pmd_entry = make_table_entry(kernel_to_physical(pte_table));
        return pte_table;
    }
    return NULL;
}

static uint64_t* walk_table(uint64_t* pgd, uintptr_t vaddr, int alloc) {
    uint64_t* pte_table = walk_l3_table(pgd, vaddr, alloc);
    if (!pte_table) return NULL;
    return &pte_table[pte_index(vaddr)];
}

static int lookup_user_leaf(uint64_t* pgd, uintptr_t vaddr,
                            uint64_t** out_pte, int* out_is_block_2m) {
    uint64_t pte0 = pgd[pgd_index(vaddr)];
    if (!is_table(pte0)) return -1;
    uint64_t* pud = physical_to_kernel(pte_to_paddr(pte0));
    uint64_t pte1 = pud[pud_index(vaddr)];
    if (!is_table(pte1)) return -1;
    uint64_t* pmd = physical_to_kernel(pte_to_paddr(pte1));
    uint64_t* pmd_entry = &pmd[pmd_index(vaddr)];
    uint64_t pte2 = *pmd_entry;
    if (is_block(pte2)) {
        *out_pte = pmd_entry;
        *out_is_block_2m = 1;
        return 0;
    }
    if (!is_table(pte2)) return -1;
    uint64_t* pte_table = physical_to_kernel(pte_to_paddr(pte2));
    *out_pte = &pte_table[pte_index(vaddr)];
    *out_is_block_2m = 0;
    return 0;
}

// ARMv8-A Break-Before-Make split of a 2 MiB user L2 block into 512 4 KiB L3 PTEs.
static int split_user_block_2m(AddressSpace* as, uint64_t* pmd_entry) {
    uint64_t block = *pmd_entry;
    if (!is_block(block)) return 0;

    uint64_t* l3 = alloc_table();
    if (!l3) return -1;

    uintptr_t base_pa = pte_to_paddr(block) & ~(MMU_PMD_SIZE - 1ULL);
    uint64_t flags = block & ~PTE_OUTPUT_ADDRESS_MASK;
    for (unsigned int i = 0; i < MMU_PTE_PER_TABLE; i++) {
        l3[i] = make_page_entry(base_pa + ((uintptr_t)i << MMU_PTE_SHIFT),
                                flags);
    }
    *pmd_entry = 0;
    mmu_tlb_invalidate_address_space(as);
    *pmd_entry = make_table_entry(kernel_to_physical(l3));
    arch_mmu_publish_pte();
    return 0;
}

int mmu_prepare_split_range(AddressSpace* as, uintptr_t start, uintptr_t end) {
    if (!as || !as->pgd || start >= end || end > USER_STACK_TOP) return 0;
    start &= ~((uintptr_t)MMU_PAGE_SIZE - 1U);
    if ((start & (MMU_PMD_SIZE - 1ULL)) != 0) {
        uint64_t* pmd_entry = walk_pmd_entry(as->pgd, start, 0);
        if (pmd_entry && is_block(*pmd_entry)) {
            if (split_user_block_2m(as, pmd_entry) < 0) return -1;
        }
    }
    if ((end & (MMU_PMD_SIZE - 1ULL)) != 0) {
        uintptr_t tail = end - MMU_PAGE_SIZE;
        uint64_t* pmd_entry = walk_pmd_entry(as->pgd, tail, 0);
        if (pmd_entry && is_block(*pmd_entry)) {
            if (split_user_block_2m(as, pmd_entry) < 0) return -1;
        }
    }
    return 0;
}

uint64_t* mmu_walk_user_pte(AddressSpace* as, uintptr_t vaddr, int alloc) {
    if (!as || !as->pgd || vaddr >= USER_STACK_TOP) return NULL;
    return walk_table(as->pgd, vaddr, alloc);
}

// ============================================================================
// Public API: Mapping & Validation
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

static void release_block_2m_frames(uintptr_t base_pa, uint64_t flags) {
    uint64_t backing = flags & PTE_BACKING_MASK;
    if (backing == PTE_BACKING_DEVICE) return;
    for (unsigned int i = 0; i < MMU_PTE_PER_TABLE; i++) {
        mapping_frame_release(base_pa + ((uintptr_t)i << MMU_PTE_SHIFT), flags);
    }
}

static int area_has_private_commit(const VmArea* area) {
    return vm_area_counts_commit(area);
}

static int user_mapping_matches_area_direct(const VmArea* area,
                                            uint64_t flags) {
    if ((flags & PTE_USER) == 0) return 1;
    if ((flags & PTE_NG) == 0) return 0;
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

static int user_mapping_matches_area(const AddressSpace* as, uintptr_t vaddr,
                                     uint64_t flags) {
    if ((flags & PTE_USER) == 0) return 1;
    if ((flags & PTE_NG) == 0) return 0;
    return user_mapping_matches_area_direct(
        vm_area_find(&as->vm.areas, vaddr), flags);
}

int mmu_map_page_area_pte(AddressSpace* as, const VmArea* area, uintptr_t vaddr,
                          uint64_t* pte, uintptr_t paddr, uint64_t flags) {
    if (!as || !as->pgd || !pte) return -1;
    if ((vaddr & (MMU_PAGE_SIZE - 1U)) != 0) return -1;
    if ((paddr & (MMU_PAGE_SIZE - 1U)) != 0) return -1;
    if (!user_mapping_matches_area_direct(area, flags)) return -1;
    if (*pte & PTE_VALID) {
        LOG_WARN0("mmu_map_page: already mapped\n");
        return -1;
    }

    int account_resident = (flags & PTE_USER) != 0
        && (flags & PTE_BACKING_MASK) != PTE_BACKING_DEVICE
        && as != &kernel_as;
    if (account_resident) {
        NevaStatus quota_status = vm_quota_resident_acquire(&as->vm);
        if (quota_status != NEVA_STATUS_OK) return quota_status;
    }

    if (mapping_frame_acquire(paddr, flags) < 0) {
        if (account_resident) vm_quota_resident_release(&as->vm);
        return -1;
    }

    *pte = make_page_entry(paddr, flags);
    if (account_resident && (flags & PTE_BACKING_MASK) == PTE_BACKING_PRIVATE) {
        vm_quota_materialize_area(&as->vm, area);
    }
    return 0;
}

static int map_page_internal(AddressSpace* as, uintptr_t vaddr,
                             uintptr_t paddr, uint64_t flags,
                             int materialize_commit) {
    if (!as || !as->pgd) return -1;
    if ((vaddr & (MMU_PAGE_SIZE - 1U)) != 0) return -1;
    if ((paddr & (MMU_PAGE_SIZE - 1U)) != 0) return -1;
    const VmArea* area = (flags & PTE_USER) != 0
        ? vm_area_find(&as->vm.areas, vaddr) : NULL;
    if (!user_mapping_matches_area_direct(area, flags)) return -1;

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
        LOG_WARN0("mmu_map_page: already mapped\n");
        if (account_resident) vm_quota_resident_release(&as->vm);
        return -1;
    }

    if (mapping_frame_acquire(paddr, flags) < 0) {
        if (account_resident) vm_quota_resident_release(&as->vm);
        return -1;
    }

    *pte = make_page_entry(paddr, flags);
    if (account_resident && materialize_commit
        && (flags & PTE_BACKING_MASK) == PTE_BACKING_PRIVATE) {
        vm_quota_materialize_area(&as->vm, area);
    }
    return 0;
}

int mmu_map_page(AddressSpace* as, uintptr_t vaddr, uintptr_t paddr,
                 uint64_t flags) {
    return map_page_internal(as, vaddr, paddr, flags, 1);
}

int mmu_map_pages_batch(AddressSpace* as, const VmArea* area, uintptr_t vaddr,
                        const uintptr_t* paddrs, size_t count, uint64_t flags) {
    if (!as || !as->pgd || !paddrs || count == 0) return -1;
    if ((vaddr & (MMU_PAGE_SIZE - 1U)) != 0) return -1;
    if ((flags & PTE_USER) != 0) {
        if (!area) area = vm_area_find(&as->vm.areas, vaddr);
        if (!area || vaddr < area->start
            || count > (area->end - vaddr) / MMU_PAGE_SIZE
            || !user_mapping_matches_area_direct(area, flags)) {
            return -1;
        }
    }

    int account_resident = (flags & PTE_USER) != 0
        && (flags & PTE_BACKING_MASK) != PTE_BACKING_DEVICE
        && as != &kernel_as;
    if (account_resident) {
        NevaStatus qst = vm_quota_resident_acquire_batch(&as->vm,
                                                         (uint64_t)count);
        if (qst != NEVA_STATUS_OK) return qst;
    }

    size_t mapped = 0;
    uint64_t* cached_l3 = NULL;
    uintptr_t cached_pmd_key = UINTPTR_MAX;
    int rc = 0;
    for (size_t i = 0; i < count; i++) {
        uintptr_t va = vaddr + i * MMU_PAGE_SIZE;
        uintptr_t pa = paddrs[i];
        if ((pa & (MMU_PAGE_SIZE - 1U)) != 0) {
            rc = -1;
            break;
        }
        uintptr_t pmd_key = va >> MMU_PMD_SHIFT;
        if (pmd_key != cached_pmd_key) {
            cached_l3 = walk_l3_table(as->pgd, va, 1);
            if (!cached_l3) {
                rc = -1;
                break;
            }
            cached_pmd_key = pmd_key;
        }
        uint64_t* pte = &cached_l3[pte_index(va)];
        if (*pte & PTE_VALID) {
            rc = -1;
            break;
        }
        if (mapping_frame_acquire(pa, flags) < 0) {
            rc = -1;
            break;
        }
        *pte = make_page_entry(pa, flags);
        mapped++;
    }

    if (rc < 0) {
        if (mapped > 0) {
            mmu_unmap_range(as, vaddr, vaddr + mapped * MMU_PAGE_SIZE);
        }
        if (account_resident && count > mapped) {
            vm_quota_resident_release_batch(&as->vm,
                                            (uint64_t)(count - mapped));
        }
        return rc;
    }
    if (account_resident && (flags & PTE_BACKING_MASK) == PTE_BACKING_PRIVATE
        && area && vm_area_counts_commit(area)) {
        for (size_t i = 0; i < count; i++) {
            vm_quota_materialize_area(&as->vm, area);
        }
    }
    return 0;
}

int mmu_map_user_block_2m(AddressSpace* as, uintptr_t vaddr, uintptr_t paddr,
                          uint64_t flags) {
    if (!as || as == &kernel_as || !as->pgd) return -1;
    if ((vaddr & (MMU_PMD_SIZE - 1ULL)) != 0
        || (paddr & (MMU_PMD_SIZE - 1ULL)) != 0
        || vaddr > USER_STACK_TOP - MMU_PMD_SIZE) {
        return -1;
    }
    uint64_t backing = flags & PTE_BACKING_MASK;
    if ((flags & PTE_USER) == 0 || (flags & PTE_NG) == 0
        || (backing != PTE_BACKING_DEVICE && backing != PTE_BACKING_SHM)) {
        return -1;
    }
    const VmArea* area = vm_area_find(&as->vm.areas, vaddr);
    if (!area || vaddr < area->start || vaddr + MMU_PMD_SIZE > area->end
        || !user_mapping_matches_area_direct(area, flags)) {
        return -1;
    }

    uint64_t* pmd_entry = walk_pmd_entry(as->pgd, vaddr, 1);
    if (!pmd_entry || *pmd_entry != 0) return -1;

    int account_resident = (backing == PTE_BACKING_SHM);
    if (account_resident) {
        NevaStatus qst = vm_quota_resident_acquire_batch(&as->vm,
                                                         MMU_PTE_PER_TABLE);
        if (qst != NEVA_STATUS_OK) return qst;
        for (unsigned int i = 0; i < MMU_PTE_PER_TABLE; i++) {
            uintptr_t pa = paddr + ((uintptr_t)i << MMU_PTE_SHIFT);
            if (pmm_frame_acquire(pa) < 0) {
                while (i > 0) {
                    i--;
                    (void)pmm_frame_release(
                        paddr + ((uintptr_t)i << MMU_PTE_SHIFT));
                }
                vm_quota_resident_release_batch(&as->vm, MMU_PTE_PER_TABLE);
                return -1;
            }
        }
    }

    *pmd_entry = make_block_entry(paddr, flags);
    return 0;
}

int mmu_remap_page(AddressSpace* as, uintptr_t vaddr, uint64_t flags) {
    if (!as || !as->pgd) return -1;
    if (!user_mapping_matches_area(as, vaddr, flags)) return -1;

    uint64_t* pte = NULL;
    int is_block_2m = 0;
    if (lookup_user_leaf(as->pgd, vaddr, &pte, &is_block_2m) < 0) return -1;
    if (is_block_2m) {
        if (split_user_block_2m(as, pte) < 0) return -1;
        pte = walk_table(as->pgd, vaddr, 0);
    }
    if (!pte || !(*pte & PTE_VALID)) return -1;

    uintptr_t paddr = pte_to_paddr(*pte);
    uint64_t old_flags = *pte & ~0x0000FFFFFFFFF000ULL;
    if ((old_flags & PTE_BACKING_MASK) != (flags & PTE_BACKING_MASK)) return -1;
    uint64_t new_pte = make_page_entry(paddr, flags);
    uint64_t memory_type_mask = 7ULL << 2;
    if ((*pte & memory_type_mask) != (new_pte & memory_type_mask)) {
        *pte = 0;
        mmu_tlb_invalidate_page(as, vaddr);
        *pte = new_pte;
        arch_mmu_publish_pte();
    } else {
        *pte = new_pte;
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

void mmu_remap_private_range(AddressSpace* as, uintptr_t start,
                             uintptr_t end, VmProt prot) {
    if (!as || !as->pgd || start >= end) return;
    start &= ~((uintptr_t)MMU_PAGE_SIZE - 1U);
    uintptr_t pending[4];
    uint32_t pending_count = 0U;
    int flush_asid = 0;
    uint64_t memory_type_mask = 7ULL << 2;
    const VmArea* area_cursor = vm_area_lower_bound(&as->vm.areas, start);
    uintptr_t va = start;
    while (va < end) {
        uint64_t pte0 = as->pgd[pgd_index(va)];
        if (!is_table(pte0)) {
            uintptr_t next = ((va >> MMU_PGD_SHIFT) + 1ULL) << MMU_PGD_SHIFT;
            if (next <= va || next >= end) break;
            va = next;
            continue;
        }
        uint64_t* pud = physical_to_kernel(pte_to_paddr(pte0));
        uint64_t pte1 = pud[pud_index(va)];
        if (!is_table(pte1)) {
            uintptr_t next = ((va >> MMU_PUD_SHIFT) + 1ULL) << MMU_PUD_SHIFT;
            if (next <= va || next >= end) break;
            va = next;
            continue;
        }
        uint64_t* pmd = physical_to_kernel(pte_to_paddr(pte1));
        uint64_t pte2 = pmd[pmd_index(va)];
        if (!is_table(pte2)) {
            uintptr_t next = ((va >> MMU_PMD_SHIFT) + 1ULL) << MMU_PMD_SHIFT;
            if (next <= va || next >= end) break;
            va = next;
            continue;
        }
        uint64_t* pte_table = physical_to_kernel(pte_to_paddr(pte2));
        uintptr_t pmd_end = ((va >> MMU_PMD_SHIFT) + 1ULL) << MMU_PMD_SHIFT;
        uintptr_t slice_end = (pmd_end > va && pmd_end < end) ? pmd_end : end;
        while (va < slice_end) {
            uint64_t* pte = &pte_table[pte_index(va)];
            if ((*pte & PTE_VALID)
                && (*pte & PTE_BACKING_MASK) == PTE_BACKING_PRIVATE) {
                while (area_cursor && area_cursor->end <= va) {
                    area_cursor = area_cursor->next;
                }
                const VmArea* area = (area_cursor && va >= area_cursor->start
                                      && va < area_cursor->end)
                    ? area_cursor : NULL;
                uintptr_t paddr = pte_to_paddr(*pte);
                uint64_t new_flags = mmu_private_page_flags(paddr, prot);
                if (user_mapping_matches_area_direct(area, new_flags)) {
                    if ((prot & VM_PROT_EXEC) != 0) {
                        mmu_sync_instruction_page(paddr);
                    }
                    uint64_t new_pte = make_page_entry(paddr, new_flags);
                    if ((*pte & memory_type_mask)
                        != (new_pte & memory_type_mask)) {
                        *pte = 0;
                        mmu_tlb_invalidate_page(as, va);
                        *pte = new_pte;
                        arch_mmu_publish_pte();
                    } else if (*pte != new_pte) {
                        *pte = new_pte;
                        if (pending_count < 4U) {
                            pending[pending_count++] = va;
                        } else {
                            flush_asid = 1;
                        }
                    }
                }
            }
            uintptr_t next = va + MMU_PAGE_SIZE;
            if (next <= va) goto flush;
            va = next;
        }
    }
flush:
    if (flush_asid) {
        mmu_tlb_invalidate_address_space(as);
    } else {
        for (uint32_t i = 0; i < pending_count; i++) {
            mmu_tlb_invalidate_page(as, pending[i]);
        }
    }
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

int mmu_resolve_cow_pte(AddressSpace* as, const VmArea* area, uintptr_t vaddr,
                        uint64_t* pte, uintptr_t expected_paddr,
                        uintptr_t replacement_paddr) {
    if (!as || !as->pgd || !pte || expected_paddr == 0
        || (expected_paddr & (MMU_PAGE_SIZE - 1U)) != 0
        || (replacement_paddr != 0
            && (replacement_paddr & (MMU_PAGE_SIZE - 1U)) != 0)) {
        return -1;
    }
    if (!(*pte & PTE_VALID) || !(*pte & PTE_USER)
        || (*pte & PTE_BACKING_MASK) != PTE_BACKING_PRIVATE
        || (*pte & PTE_SW_COW) == 0 || (*pte & PTE_RO) == 0
        || pte_to_paddr(*pte) != expected_paddr) {
        return -1;
    }

    uintptr_t new_paddr = replacement_paddr != 0
        ? replacement_paddr : expected_paddr;
    uint64_t flags = (*pte & ~PTE_OUTPUT_ADDRESS_MASK)
        & ~(PTE_RO | PTE_SW_COW);
    if (!user_mapping_matches_area_direct(area, flags)) return -1;
    uint64_t new_pte = make_page_entry(new_paddr, flags);
    if (replacement_paddr != 0) {
        *pte = 0;
        mmu_tlb_invalidate_page(as, vaddr);
        *pte = new_pte;
        arch_mmu_publish_pte();
        mapping_frame_release(expected_paddr,
                              PTE_USER_PRIVATE_RO | PTE_SW_COW);
    } else {
        *pte = new_pte;
        mmu_tlb_invalidate_page(as, vaddr);
    }
    return 0;
}

int mmu_resolve_cow_page(AddressSpace* as, uintptr_t vaddr,
                         uintptr_t expected_paddr,
                         uintptr_t replacement_paddr) {
    if (!as || !as->pgd) return -1;
    uint64_t* pte = walk_table(as->pgd, vaddr, 0);
    if (!pte) return -1;
    const VmArea* area = vm_area_find(&as->vm.areas, vaddr);
    return mmu_resolve_cow_pte(as, area, vaddr, pte,
                               expected_paddr, replacement_paddr);
}

uintptr_t mmu_unmap_page(AddressSpace* as, uintptr_t vaddr) {
    if (!as || !as->pgd) return 0;

    uint64_t* pte = NULL;
    int is_block_2m = 0;
    if (lookup_user_leaf(as->pgd, vaddr, &pte, &is_block_2m) < 0) return 0;
    if (is_block_2m) {
        if (split_user_block_2m(as, pte) < 0) return 0;
        pte = walk_table(as->pgd, vaddr, 0);
    }
    if (!pte || !(*pte & PTE_VALID)) return 0;

    uintptr_t paddr = pte_to_paddr(*pte);
    uint64_t flags = *pte & ~0x0000FFFFFFFFF000ULL;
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

#define MMU_UNMAP_BATCH_MAX 32U

typedef struct {
    uintptr_t paddr;
    uint64_t flags;
    uintptr_t vaddr;
    uint32_t pages;
} MmuUnmapBatchEntry;

static int unmap_backing_matches(uint64_t pte, int vmo_only) {
    if (!vmo_only) return 1;
    uint64_t backing = pte & PTE_BACKING_MASK;
    return backing == PTE_BACKING_VM_OBJECT || backing == PTE_BACKING_DEVICE;
}

// Coalesced single-shootdown range unmap (NV-H10):
// <= 32 pages are collected in a small stack buffer; larger ranges clear
// PTE_VALID in place across the entire range, execute ONE tlbi aside1is,
// and reclaim frames + batched quotas in pass 2.
static void mmu_unmap_range_filtered(AddressSpace* as, uintptr_t start,
                                     uintptr_t end, int vmo_only) {
    if (!as || !as->pgd || start >= end) return;
    start &= ~((uintptr_t)MMU_PAGE_SIZE - 1U);

    MmuUnmapBatchEntry batch[MMU_UNMAP_BATCH_MAX];
    uint32_t batch_count = 0U;
    int overflow = 0;
    uintptr_t overflow_start = 0;
    uint64_t demat_total = 0;
    uint64_t resident_total = 0;
    int is_user_as = (as != &kernel_as);
    const VmArea* area_cursor = is_user_as
        ? vm_area_lower_bound(&as->vm.areas, start) : NULL;

    uintptr_t va = start;
    while (va < end) {
        uint64_t pte0 = as->pgd[pgd_index(va)];
        if (!is_table(pte0)) {
            uintptr_t next = ((va >> MMU_PGD_SHIFT) + 1ULL) << MMU_PGD_SHIFT;
            if (next <= va || next >= end) break;
            va = next;
            continue;
        }
        uint64_t* pud = physical_to_kernel(pte_to_paddr(pte0));
        uint64_t pte1 = pud[pud_index(va)];
        if (!is_table(pte1)) {
            uintptr_t next = ((va >> MMU_PUD_SHIFT) + 1ULL) << MMU_PUD_SHIFT;
            if (next <= va || next >= end) break;
            va = next;
            continue;
        }
        uint64_t* pmd = physical_to_kernel(pte_to_paddr(pte1));
        unsigned int pmd_i = pmd_index(va);
        uint64_t pte2 = pmd[pmd_i];
        uintptr_t pmd_base = va & ~(MMU_PMD_SIZE - 1ULL);
        uintptr_t pmd_end = pmd_base + MMU_PMD_SIZE;

        if (is_block(pte2)) {
            if ((pte2 & PTE_USER) != 0 && unmap_backing_matches(pte2, vmo_only)) {
                if (start <= pmd_base && end >= pmd_end) {
                    uintptr_t base_pa = pte_to_paddr(pte2)
                        & ~(MMU_PMD_SIZE - 1ULL);
                    uint64_t flags = pte2 & ~PTE_OUTPUT_ADDRESS_MASK;
                    if (!overflow && batch_count < MMU_UNMAP_BATCH_MAX) {
                        pmd[pmd_i] = 0;
                        batch[batch_count++] = (MmuUnmapBatchEntry){
                            .paddr = base_pa,
                            .flags = flags,
                            .vaddr = pmd_base,
                            .pages = MMU_PTE_PER_TABLE,
                        };
                    } else {
                        if (!overflow) {
                            overflow = 1;
                            overflow_start = pmd_base;
                        }
                        pmd[pmd_i] = pte2 & ~PTE_VALID;
                    }
                    if (pmd_end <= va || pmd_end >= end) break;
                    va = pmd_end;
                    continue;
                }
                if (split_user_block_2m(as, &pmd[pmd_i]) < 0) {
                    if (pmd_end <= va || pmd_end >= end) break;
                    va = pmd_end;
                    continue;
                }
                pte2 = pmd[pmd_i];
            } else {
                if (pmd_end <= va || pmd_end >= end) break;
                va = pmd_end;
                continue;
            }
        }
        if (!is_table(pte2)) {
            if (pmd_end <= va || pmd_end >= end) break;
            va = pmd_end;
            continue;
        }

        uint64_t* pte_table = physical_to_kernel(pte_to_paddr(pte2));
        uintptr_t slice_end = (pmd_end > va && pmd_end < end) ? pmd_end : end;
        while (va < slice_end) {
            uint64_t* pte = &pte_table[pte_index(va)];
            uint64_t entry = *pte;
            if ((entry & PTE_VALID) && unmap_backing_matches(entry, vmo_only)) {
                uint64_t flags = entry & ~0x0000FFFFFFFFF000ULL;
                if (is_user_as && (flags & PTE_USER) != 0) {
                    uint64_t backing = flags & PTE_BACKING_MASK;
                    if (backing != PTE_BACKING_DEVICE) {
                        resident_total++;
                        if (backing == PTE_BACKING_PRIVATE) {
                            while (area_cursor && area_cursor->end <= va) {
                                area_cursor = area_cursor->next;
                            }
                            if (area_cursor && va >= area_cursor->start
                                && va < area_cursor->end
                                && vm_area_counts_commit(area_cursor)) {
                                demat_total++;
                            }
                        }
                    }
                }
                if (!overflow && batch_count < MMU_UNMAP_BATCH_MAX) {
                    *pte = 0;
                    batch[batch_count++] = (MmuUnmapBatchEntry){
                        .paddr = pte_to_paddr(entry),
                        .flags = flags,
                        .vaddr = va,
                        .pages = 1U,
                    };
                } else {
                    if (!overflow) {
                        overflow = 1;
                        overflow_start = va;
                    }
                    *pte = entry & ~PTE_VALID;
                }
            }
            uintptr_t next = va + MMU_PAGE_SIZE;
            if (next <= va) goto finish;
            va = next;
        }
    }

finish:
    if (batch_count == 0U && !overflow) return;

    // Single coalesced TLB invalidation across ALL unmapped entries.
    int has_block = 0;
    for (uint32_t i = 0; i < batch_count; i++) {
        if (batch[i].pages > 1U) {
            has_block = 1;
            break;
        }
    }
    if (overflow || has_block || batch_count > 4U) {
        mmu_tlb_invalidate_address_space(as);
    } else {
        for (uint32_t i = 0; i < batch_count; i++) {
            mmu_tlb_invalidate_page(as, batch[i].vaddr);
        }
    }

    // Restore commit credits before releasing resident frames back to PMM
    // so another CPU cannot allocate freed frames ahead of commit restoration.
    if (is_user_as && demat_total != 0) {
        vm_quota_dematerialize_batch(&as->vm, demat_total);
    }

    for (uint32_t i = 0; i < batch_count; i++) {
        if (batch[i].pages > 1U) {
            release_block_2m_frames(batch[i].paddr, batch[i].flags);
            if (is_user_as && (batch[i].flags & PTE_USER) != 0
                && (batch[i].flags & PTE_BACKING_MASK) != PTE_BACKING_DEVICE) {
                resident_total += batch[i].pages;
            }
        } else {
            mapping_frame_release(batch[i].paddr, batch[i].flags);
        }
    }

    if (overflow) {
        va = overflow_start;
        while (va < end) {
            uint64_t pte0 = as->pgd[pgd_index(va)];
            if (!is_table(pte0)) {
                uintptr_t next = ((va >> MMU_PGD_SHIFT) + 1ULL)
                    << MMU_PGD_SHIFT;
                if (next <= va || next >= end) break;
                va = next;
                continue;
            }
            uint64_t* pud = physical_to_kernel(pte_to_paddr(pte0));
            uint64_t pte1 = pud[pud_index(va)];
            if (!is_table(pte1)) {
                uintptr_t next = ((va >> MMU_PUD_SHIFT) + 1ULL)
                    << MMU_PUD_SHIFT;
                if (next <= va || next >= end) break;
                va = next;
                continue;
            }
            uint64_t* pmd = physical_to_kernel(pte_to_paddr(pte1));
            unsigned int pmd_i = pmd_index(va);
            uint64_t pte2 = pmd[pmd_i];
            uintptr_t pmd_end = ((va >> MMU_PMD_SHIFT) + 1ULL) << MMU_PMD_SHIFT;

            if (pte2 != 0 && (pte2 & PTE_VALID) == 0
                && (pte2 & PTE_TABLE) == 0) {
                pmd[pmd_i] = 0;
                uintptr_t base_pa = pte_to_paddr(pte2)
                    & ~(MMU_PMD_SIZE - 1ULL);
                uint64_t flags = pte2 & ~PTE_OUTPUT_ADDRESS_MASK;
                release_block_2m_frames(base_pa, flags);
                if (is_user_as && (flags & PTE_USER) != 0
                    && (flags & PTE_BACKING_MASK) != PTE_BACKING_DEVICE) {
                    resident_total += MMU_PTE_PER_TABLE;
                }
                if (pmd_end <= va || pmd_end >= end) break;
                va = pmd_end;
                continue;
            }
            if (!is_table(pte2)) {
                if (pmd_end <= va || pmd_end >= end) break;
                va = pmd_end;
                continue;
            }
            uint64_t* pte_table = physical_to_kernel(pte_to_paddr(pte2));
            uintptr_t slice_end = (pmd_end > va && pmd_end < end)
                ? pmd_end : end;
            while (va < slice_end) {
                uint64_t* pte = &pte_table[pte_index(va)];
                uint64_t entry = *pte;
                if (entry != 0 && (entry & PTE_VALID) == 0) {
                    *pte = 0;
                    mapping_frame_release(pte_to_paddr(entry),
                                          entry & ~0x0000FFFFFFFFF000ULL);
                }
                uintptr_t next = va + MMU_PAGE_SIZE;
                if (next <= va) goto done_quota;
                va = next;
            }
        }
    }

done_quota:
    if (is_user_as && resident_total != 0) {
        vm_quota_resident_release_batch(&as->vm, resident_total);
    }
}

void mmu_unmap_range(AddressSpace* as, uintptr_t start, uintptr_t end) {
    mmu_unmap_range_filtered(as, start, end, 0);
}

void mmu_unmap_vmo_only_range(AddressSpace* as, uintptr_t start,
                              uintptr_t end) {
    mmu_unmap_range_filtered(as, start, end, 1);
}

int mmu_count_private_pages_range(AddressSpace* as, uintptr_t start,
                                  uintptr_t end, size_t* count_out) {
    if (!as || !as->pgd || !count_out || start >= end) return -1;
    start &= ~((uintptr_t)MMU_PAGE_SIZE - 1U);
    size_t count = 0;
    int check_retained = vm_retained_has_in_range(&as->vm, start, end);
    uintptr_t va = start;
    while (va < end) {
        uint64_t pte0 = as->pgd[pgd_index(va)];
        if (!is_table(pte0)) {
            uintptr_t next = ((va >> MMU_PGD_SHIFT) + 1ULL) << MMU_PGD_SHIFT;
            if (next <= va || next >= end) break;
            va = next;
            continue;
        }
        uint64_t* pud = physical_to_kernel(pte_to_paddr(pte0));
        uint64_t pte1 = pud[pud_index(va)];
        if (!is_table(pte1)) {
            uintptr_t next = ((va >> MMU_PUD_SHIFT) + 1ULL) << MMU_PUD_SHIFT;
            if (next <= va || next >= end) break;
            va = next;
            continue;
        }
        uint64_t* pmd = physical_to_kernel(pte_to_paddr(pte1));
        uint64_t pte2 = pmd[pmd_index(va)];
        if (!is_table(pte2)) {
            uintptr_t next = ((va >> MMU_PMD_SHIFT) + 1ULL) << MMU_PMD_SHIFT;
            if (next <= va || next >= end) break;
            va = next;
            continue;
        }
        uint64_t* pte_table = physical_to_kernel(pte_to_paddr(pte2));
        uintptr_t pmd_end = ((va >> MMU_PMD_SHIFT) + 1ULL) << MMU_PMD_SHIFT;
        uintptr_t slice_end = (pmd_end > va && pmd_end < end) ? pmd_end : end;
        while (va < slice_end) {
            uint64_t entry = pte_table[pte_index(va)];
            if ((entry & PTE_VALID)
                && (entry & PTE_BACKING_MASK) == PTE_BACKING_PRIVATE) {
                if (check_retained && vm_retained_find(&as->vm, va) != 0) {
                    return -1;
                }
                count++;
            }
            uintptr_t next = va + MMU_PAGE_SIZE;
            if (next <= va) goto out;
            va = next;
        }
    }
out:
    *count_out = count;
    return 0;
}

void mmu_hide_private_range(AddressSpace* as, uintptr_t start, uintptr_t end,
                            VmRetainedReservation* retained) {
    if (!as || !as->pgd || !retained || start >= end) return;
    start &= ~((uintptr_t)MMU_PAGE_SIZE - 1U);
    uintptr_t pending[4];
    uint32_t pending_count = 0U;
    int flush_asid = 0;
    uintptr_t va = start;
    while (va < end) {
        uint64_t pte0 = as->pgd[pgd_index(va)];
        if (!is_table(pte0)) {
            uintptr_t next = ((va >> MMU_PGD_SHIFT) + 1ULL) << MMU_PGD_SHIFT;
            if (next <= va || next >= end) break;
            va = next;
            continue;
        }
        uint64_t* pud = physical_to_kernel(pte_to_paddr(pte0));
        uint64_t pte1 = pud[pud_index(va)];
        if (!is_table(pte1)) {
            uintptr_t next = ((va >> MMU_PUD_SHIFT) + 1ULL) << MMU_PUD_SHIFT;
            if (next <= va || next >= end) break;
            va = next;
            continue;
        }
        uint64_t* pmd = physical_to_kernel(pte_to_paddr(pte1));
        uint64_t pte2 = pmd[pmd_index(va)];
        if (!is_table(pte2)) {
            uintptr_t next = ((va >> MMU_PMD_SHIFT) + 1ULL) << MMU_PMD_SHIFT;
            if (next <= va || next >= end) break;
            va = next;
            continue;
        }
        uint64_t* pte_table = physical_to_kernel(pte_to_paddr(pte2));
        uintptr_t pmd_end = ((va >> MMU_PMD_SHIFT) + 1ULL) << MMU_PMD_SHIFT;
        uintptr_t slice_end = (pmd_end > va && pmd_end < end) ? pmd_end : end;
        while (va < slice_end) {
            uint64_t* pte = &pte_table[pte_index(va)];
            uint64_t entry = *pte;
            if ((entry & PTE_VALID)
                && (entry & PTE_BACKING_MASK) == PTE_BACKING_PRIVATE) {
                uintptr_t paddr = pte_to_paddr(entry);
                *pte = 0;
                (void)vm_retained_publish(&as->vm, retained, va, paddr);
                if (pending_count < 4U) pending[pending_count++] = va;
                else flush_asid = 1;
            }
            uintptr_t next = va + MMU_PAGE_SIZE;
            if (next <= va) goto flush;
            va = next;
        }
    }
flush:
    if (flush_asid) {
        mmu_tlb_invalidate_address_space(as);
    } else {
        for (uint32_t i = 0; i < pending_count; i++) {
            mmu_tlb_invalidate_page(as, pending[i]);
        }
    }
}

void mmu_restore_private_range(AddressSpace* as, uintptr_t start, uintptr_t end,
                               VmProt prot) {
    if (!as || !as->pgd || start >= end) return;
    uintptr_t pending[4];
    uint32_t pending_count = 0U;
    int flush_asid = 0;
    const VmArea* area_cursor = vm_area_lower_bound(&as->vm.areas, start);
    VmRetainedPage* page = as->vm.retained_pages;
    while (page) {
        VmRetainedPage* next = page->next;
        if (page->state == VM_PAGE_RETAINED
            && page->virtual_address >= start
            && page->virtual_address < end) {
            uintptr_t va = page->virtual_address;
            uintptr_t paddr = page->physical_address;
            const VmArea* area = (area_cursor && va >= area_cursor->start
                                  && va < area_cursor->end)
                ? area_cursor : vm_area_find(&as->vm.areas, va);
            uint64_t flags = mmu_private_page_flags(paddr, prot);
            if (user_mapping_matches_area_direct(area, flags)) {
                uint64_t* pte = walk_table(as->pgd, va, 0);
                if (pte && *pte == 0) {
                    if ((prot & VM_PROT_EXEC) != 0) {
                        mmu_sync_instruction_page(paddr);
                    }
                    *pte = make_page_entry(paddr, flags);
                    (void)vm_retained_take(&as->vm, va);
                    if (pending_count < 4U) pending[pending_count++] = va;
                    else flush_asid = 1;
                }
            }
        }
        page = next;
    }
    if (flush_asid) {
        mmu_tlb_invalidate_address_space(as);
    } else {
        for (uint32_t i = 0; i < pending_count; i++) {
            mmu_tlb_invalidate_page(as, pending[i]);
        }
    }
}

int mmu_prepare_user_tables(AddressSpace* as, uintptr_t start, uintptr_t end) {
    if (!as || !as->pgd || start >= end || end > USER_STACK_TOP) return -1;
    uintptr_t va = start;
    while (va < end) {
        if (!walk_table(as->pgd, va, 1)) return -1;
        uintptr_t next = ((va >> MMU_PMD_SHIFT) + 1ULL) << MMU_PMD_SHIFT;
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
    mmu_tlb_invalidate_page(as, vaddr);
    return 0;
}

static int table_is_empty(const uint64_t* table) {
    for (int i = 0; i < MMU_PTE_PER_TABLE; i++) {
        if (table[i] != 0) return 0;
    }
    return 1;
}

#define MMU_PRUNE_BATCH_MAX 64U

static void flush_pruned_tables(AddressSpace* as, uintptr_t* batch,
                                size_t* count) {
    if (*count == 0U) return;
    mmu_tlb_invalidate_address_space(as);
    for (size_t i = 0; i < *count; i++) {
        pmm_free_page(batch[i]);
    }
    *count = 0U;
}

static void record_pruned_table(AddressSpace* as, uintptr_t* batch,
                                size_t* count, uintptr_t table_pa) {
    batch[(*count)++] = table_pa;
    if (*count == MMU_PRUNE_BATCH_MAX) {
        flush_pruned_tables(as, batch, count);
    }
}

void mmu_prune_empty_user_tables(AddressSpace* as, uintptr_t start,
                                 uintptr_t end) {
    if (!as || as == &kernel_as || !as->pgd || start >= end
        || end > USER_STACK_TOP) {
        return;
    }

    uintptr_t pruned[MMU_PRUNE_BATCH_MAX];
    size_t pruned_count = 0U;

    uintptr_t va = start & ~((uintptr_t)MMU_PAGE_SIZE - 1U);
    while (va < end) {
        unsigned int pgd_i = pgd_index(va);
        if (!is_table(as->pgd[pgd_i])) {
            uintptr_t next = ((va >> MMU_PGD_SHIFT) + 1ULL) << MMU_PGD_SHIFT;
            if (next <= va) break;
            va = next;
            continue;
        }
        uint64_t* pud = physical_to_kernel(pte_to_paddr(as->pgd[pgd_i]));
        unsigned int pud_i = pud_index(va);
        if (!is_table(pud[pud_i])) {
            if (pud[pud_i] == 0 && table_is_empty(pud)) {
                uintptr_t pud_pa = kernel_to_physical(pud);
                as->pgd[pgd_i] = 0;
                record_pruned_table(as, pruned, &pruned_count, pud_pa);
                uintptr_t next = ((va >> MMU_PGD_SHIFT) + 1ULL)
                    << MMU_PGD_SHIFT;
                if (next <= va) break;
                va = next;
                continue;
            }
            uintptr_t next = ((va >> MMU_PUD_SHIFT) + 1ULL) << MMU_PUD_SHIFT;
            if (next <= va) break;
            va = next;
            continue;
        }
        uint64_t* pmd = physical_to_kernel(pte_to_paddr(pud[pud_i]));
        unsigned int pmd_i = pmd_index(va);
        uint64_t* pte_table = is_table(pmd[pmd_i])
            ? physical_to_kernel(pte_to_paddr(pmd[pmd_i])) : NULL;

        uintptr_t pmd_base = va & ~(MMU_PMD_SIZE - 1ULL);
        uintptr_t pmd_end = pmd_base + MMU_PMD_SIZE;
        int pmd_slot_empty = (pmd[pmd_i] == 0);
        if (pte_table && table_is_empty(pte_table)
            && !vm_retained_has_in_range(&as->vm, pmd_base, pmd_end)) {
            uintptr_t pte_pa = kernel_to_physical(pte_table);
            pmd[pmd_i] = 0;
            pmd_slot_empty = 1;
            record_pruned_table(as, pruned, &pruned_count, pte_pa);
        }
        // Only scan parent PMD/PUD tables when a child slot actually became empty.
        if (pmd_slot_empty && table_is_empty(pmd)) {
            uintptr_t pmd_pa = kernel_to_physical(pmd);
            pud[pud_i] = 0;
            record_pruned_table(as, pruned, &pruned_count, pmd_pa);
            if (table_is_empty(pud)) {
                uintptr_t pud_pa = kernel_to_physical(pud);
                as->pgd[pgd_i] = 0;
                record_pruned_table(as, pruned, &pruned_count, pud_pa);
                uintptr_t next = ((va >> MMU_PGD_SHIFT) + 1ULL)
                    << MMU_PGD_SHIFT;
                if (next <= va) break;
                va = next;
                continue;
            }
            uintptr_t next = ((va >> MMU_PUD_SHIFT) + 1ULL) << MMU_PUD_SHIFT;
            if (next <= va) break;
            va = next;
            continue;
        }

        if (pmd_end <= va) break;
        va = pmd_end;
    }
    flush_pruned_tables(as, pruned, &pruned_count);
}

uintptr_t mmu_get_physical(AddressSpace* as, uintptr_t vaddr) {
    if (!as || !as->pgd) return 0;

    uint64_t pte0 = as->pgd[pgd_index(vaddr)];
    if (!is_table(pte0)) return 0;

    uint64_t* pud = physical_to_kernel(pte_to_paddr(pte0));
    uint64_t pte1 = pud[pud_index(vaddr)];
    if (is_block(pte1)) {
        uintptr_t mask = (1ULL << MMU_PUD_SHIFT) - 1ULL;
        return (pte_to_paddr(pte1) & ~mask)
            | (vaddr & mask & ~((uintptr_t)MMU_PAGE_SIZE - 1U));
    }
    if (!is_table(pte1)) return 0;

    uint64_t* pmd = physical_to_kernel(pte_to_paddr(pte1));
    uint64_t pte2 = pmd[pmd_index(vaddr)];
    if (is_block(pte2)) return block_2m_to_paddr(pte2, vaddr);
    if (!is_table(pte2)) return 0;

    uint64_t* pte_table = physical_to_kernel(pte_to_paddr(pte2));
    uint64_t pte3 = pte_table[pte_index(vaddr)];
    if (!(pte3 & PTE_VALID)) return 0;

    return pte_to_paddr(pte3);
}

uintptr_t mmu_get_vmo_physical(AddressSpace* as, uintptr_t vaddr) {
    if (!as || !as->pgd) return 0;
    uint64_t* pte = NULL;
    int is_block_2m = 0;
    if (lookup_user_leaf(as->pgd, vaddr, &pte, &is_block_2m) < 0) return 0;
    if (!(*pte & PTE_VALID) || !(*pte & PTE_USER)
        || (*pte & PTE_BACKING_MASK) != PTE_BACKING_VM_OBJECT) {
        return 0;
    }
    return is_block_2m ? block_2m_to_paddr(*pte, vaddr) : pte_to_paddr(*pte);
}

int mmu_translate_user(AddressSpace* as, uintptr_t vaddr, int write_access,
                       uintptr_t* out_paddr) {
    if (!as || !as->pgd || !out_paddr) return -1;
    if (vaddr > MMU_USER_VA_TOP) return -1;

    uint64_t* pte = NULL;
    int is_block_2m = 0;
    if (lookup_user_leaf(as->pgd, vaddr, &pte, &is_block_2m) < 0) return -1;
    if (!(*pte & PTE_VALID) || !(*pte & PTE_USER)) return -1;
    if (write_access && (*pte & PTE_RO)) return -1;

    uintptr_t page_base = is_block_2m
        ? block_2m_to_paddr(*pte, vaddr) : pte_to_paddr(*pte);
    *out_paddr = page_base + (vaddr & (MMU_PAGE_SIZE - 1U));
    return 0;
}

int mmu_translate_and_pin_user_ram(AddressSpace* as, uintptr_t vaddr,
                                   int write_access, uintptr_t* out_paddr) {
    if (!as || !as->pgd || !out_paddr || vaddr > MMU_USER_VA_TOP) return -1;
    if (vm_address_pin(&as->vm) != NEVA_STATUS_OK) return -1;

    uint64_t irq_state = vm_address_lock(&as->vm);
    int result = -1;
    uint64_t* pte = NULL;
    int is_block_2m = 0;
    if (lookup_user_leaf(as->pgd, vaddr, &pte, &is_block_2m) == 0
        && (*pte & PTE_VALID) && (*pte & PTE_USER)) {
        uint64_t backing = *pte & PTE_BACKING_MASK;
        if (backing != PTE_BACKING_PRIVATE && backing != PTE_BACKING_SHM
            && backing != PTE_BACKING_VM_OBJECT) {
            result = -2;
        } else if (!write_access || (*pte & PTE_RO) == 0) {
            uintptr_t page_paddr = is_block_2m
                ? block_2m_to_paddr(*pte, vaddr) : pte_to_paddr(*pte);
            if (pmm_frame_pin(page_paddr) == 0) {
                *out_paddr = page_paddr + (vaddr & (MMU_PAGE_SIZE - 1U));
                result = 0;
            }
        }
    }
    vm_address_unlock(&as->vm, irq_state);
    vm_address_unpin(&as->vm);
    return result;
}

int mmu_promote_vm_object_cow_pte(AddressSpace* as, const VmArea* area,
                                  uintptr_t vaddr, uint64_t* pte,
                                  uintptr_t expected_vmo_paddr,
                                  uintptr_t replacement_paddr,
                                  uint64_t new_flags) {
    if (!as || !as->pgd || !pte || expected_vmo_paddr == 0
        || replacement_paddr == 0
        || (vaddr & (MMU_PAGE_SIZE - 1U)) != 0
        || (replacement_paddr & (MMU_PAGE_SIZE - 1U)) != 0
        || (new_flags & PTE_BACKING_MASK) != PTE_BACKING_PRIVATE
        || !user_mapping_matches_area_direct(area, new_flags)) {
        return -1;
    }
    if ((*pte & PTE_VALID) == 0 || (*pte & PTE_USER) == 0
        || (*pte & PTE_BACKING_MASK) != PTE_BACKING_VM_OBJECT
        || pte_to_paddr(*pte) != expected_vmo_paddr) {
        return -1;
    }
    // ARMv8 Break-Before-Make when replacing the output physical address.
    *pte = 0;
    mmu_tlb_invalidate_page(as, vaddr);
    *pte = make_page_entry(replacement_paddr, new_flags);
    arch_mmu_publish_pte();
    vm_quota_materialize_area(&as->vm, area);
    mapping_frame_release(expected_vmo_paddr, PTE_BACKING_VM_OBJECT);
    return 0;
}

int mmu_promote_vm_object_cow(AddressSpace* as, uintptr_t vaddr,
                              uintptr_t expected_vmo_paddr,
                              uintptr_t replacement_paddr,
                              uint64_t new_flags) {
    if (!as || !as->pgd) return -1;
    uint64_t* pte = walk_table(as->pgd, vaddr, 0);
    if (!pte) return -1;
    const VmArea* area = vm_area_find(&as->vm.areas, vaddr);
    return mmu_promote_vm_object_cow_pte(as, area, vaddr, pte,
                                         expected_vmo_paddr,
                                         replacement_paddr, new_flags);
}

int mmu_user_executable(AddressSpace* as, uintptr_t vaddr) {
    if (!as || !as->pgd || vaddr > MMU_USER_VA_TOP) return 0;

    uint64_t* pte = NULL;
    int is_block_2m = 0;
    if (lookup_user_leaf(as->pgd, vaddr, &pte, &is_block_2m) < 0) return 0;
    if (!(*pte & PTE_VALID) || !(*pte & PTE_USER)) return 0;
    return (*pte & PTE_UXN) == 0;
}

uint64_t mmu_user_page_state(AddressSpace* as, uintptr_t vaddr) {
    if (!as || !as->pgd || vaddr > MMU_USER_VA_TOP
        || vm_address_pin(&as->vm) != NEVA_STATUS_OK) {
        return 0;
    }
    uint64_t irq_state = vm_address_lock(&as->vm);
    uint64_t* pte = NULL;
    int is_block_2m = 0;
    uint64_t state = 0;
    if (lookup_user_leaf(as->pgd, vaddr, &pte, &is_block_2m) == 0
        && (*pte & PTE_VALID) && (*pte & PTE_USER)) {
        state = *pte & (PTE_VALID | PTE_USER | PTE_RO | PTE_SW_COW
                        | PTE_BACKING_MASK);
    }
    vm_address_unlock(&as->vm, irq_state);
    vm_address_unpin(&as->vm);
    return state;
}

int mmu_map_kernel_mmio(uintptr_t physical_base, size_t byte_length) {
    if (!kernel_mappings.pgd || byte_length == 0) return -1;
    uintptr_t start = physical_base & ~((uintptr_t)MMU_PAGE_SIZE - 1U);
    size_t offset = (size_t)(physical_base - start);
    if (offset > SIZE_MAX - byte_length) return -1;
    size_t span = offset + byte_length;
    if (span > SIZE_MAX - (MMU_PAGE_SIZE - 1U)) return -1;
    size_t aligned = (span + MMU_PAGE_SIZE - 1U)
        & ~(size_t)(MMU_PAGE_SIZE - 1U);
    if (aligned == 0 || aligned > UINTPTR_MAX - start) return -1;

    uint64_t flags = spinlock_acquire_irqsave(&g_kernel_mmu_lock_state.lock);
    int rc = 0;
    for (size_t off = 0; off < aligned; off += MMU_PAGE_SIZE) {
        uintptr_t pa = start + off;
        uintptr_t va = KERNEL_MMIO_BASE + pa;
        if (mmu_get_physical(&kernel_mappings, va) != 0) continue;
        if (mmu_map_page(&kernel_mappings, va, pa, PTE_DEVICE) < 0) {
            rc = -1;
            break;
        }
    }
    if (rc == 0) arch_mmu_publish_pte();
    spinlock_release(&g_kernel_mmu_lock_state.lock);
    spinlock_irq_restore(flags);
    return rc;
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
    uintptr_t vend = (end + MMU_PAGE_SIZE - 1U)
        & ~((uintptr_t)MMU_PAGE_SIZE - 1U);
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
    as->pgd_physical = as->pgd ? kernel_to_physical(as->pgd) : 0;
    if (!as->pgd || asid_allocate(as) != NEVA_STATUS_OK) {
        extern void kfree(void* ptr);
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
    if (!as || as == &kernel_as || as == &kernel_mappings) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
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

// ============================================================================
// Fork: Single-Pass VMA-Driven COW Clone (NV-C07)
// ============================================================================

#define FORK_WRITABLE_SLICE_MAX 64U

typedef struct {
    uint64_t* parent_l3;
    uint16_t first_pte;
    uint16_t last_pte;
} ForkWritableSlice;

static int fork_clone_retained_locked(AddressSpace* child,
                                      AddressSpace* parent,
                                      VmRetainedReservation* retained) {
    if (parent->vm.retained_count <= parent->vm.faulting_count) return 0;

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
    if (retained_count == 0) return 0;
    if (vm_retained_reserve(retained_count, retained) != NEVA_STATUS_OK) {
        return -1;
    }
    for (const VmRetainedPage* page = parent->vm.retained_pages;
         page; page = page->next) {
        if (page->state != VM_PAGE_RETAINED) continue;
        const VmArea* child_area = vm_area_find(&child->vm.areas,
                                                page->virtual_address);
        if (!child_area) continue;
        if (mmu_prepare_user_tables(child, page->virtual_address,
                                    page->virtual_address + MMU_PAGE_SIZE) < 0) {
            return -1;
        }
        int committed = area_has_private_commit(child_area);
        if (committed
            && vm_quota_transfer_to_cow_area(&child->vm, child_area)
                   != NEVA_STATUS_OK) {
            return -1;
        }
        if (vm_failure_test_should_fail(VM_FAILURE_FRAME_REFERENCE)
            || pmm_frame_share(page->physical_address, committed) < 0) {
            if (committed) {
                vm_quota_restore_from_cow_area(&child->vm, child_area);
            }
            return -1;
        }
        if (vm_quota_resident_acquire(&child->vm) != NEVA_STATUS_OK) {
            pmm_frame_share_rollback(page->physical_address, committed);
            if (committed) {
                vm_quota_restore_from_cow_area(&child->vm, child_area);
            }
            return -1;
        }
        if (vm_retained_publish(&child->vm, retained,
                                page->virtual_address,
                                page->physical_address)
            != NEVA_STATUS_OK) {
            vm_quota_resident_release(&child->vm);
            pmm_frame_share_rollback(page->physical_address, committed);
            if (committed) {
                vm_quota_restore_from_cow_area(&child->vm, child_area);
            }
            return -1;
        }
    }
    return 0;
}

// Single-pass VMA-driven fork:
// 1. Clones inheritable VMAs in O(V) (skipping DONTFORK without touching PTEs).
// 2. Walks only inheritable VM_MAP_PRIVATE VMAs in child->vm.areas once,
//    batching L3 table lookups and resident/COW quota per 2 MiB slice.
// 3. Records writable parent L3 slices during the pass so commit downgrades
//    parent PTEs without a second full 4-level walk or any vm_area_find().
// 4. Any failure before commit leaves parent PTEs byte-identical.
int mmu_fork_user_mapping(AddressSpace* child, AddressSpace* parent) {
    if (!child || !child->pgd || !parent || !parent->pgd) return -1;
    if (vm_address_pin(&parent->vm) != NEVA_STATUS_OK) return -1;
    if (vm_address_pin(&child->vm) != NEVA_STATUS_OK) {
        vm_address_unpin(&parent->vm);
        return -1;
    }

    uint64_t parent_irq_state = vm_address_lock(&parent->vm);
    uint64_t child_irq_state = vm_address_lock(&child->vm);
    int result = -1;
    VmRetainedReservation retained = { 0 };
    if (vm_area_clone_inheritable(&child->vm.areas, &parent->vm.areas)
        != NEVA_STATUS_OK) {
        goto out;
    }
    if (fork_clone_retained_locked(child, parent, &retained) < 0) {
        goto out;
    }

    ForkWritableSlice writable_slices[FORK_WRITABLE_SLICE_MAX];
    uint32_t writable_slice_count = 0U;
    int slices_overflow = 0;

    for (const VmArea* area = child->vm.areas.head; area; area = area->next) {
        if (area->kind == VM_AREA_GUARD || area->prot == VM_PROT_NONE
            || (area->map_flags & VM_MAP_PRIVATE) == 0) {
            continue;
        }
        int committed = area_has_private_commit(area);
        int area_writable = (area->prot & VM_PROT_WRITE) != 0;

        uintptr_t va = area->start;
        while (va < area->end) {
            uint64_t pte0 = parent->pgd[pgd_index(va)];
            if (!is_table(pte0)) {
                uintptr_t next = ((va >> MMU_PGD_SHIFT) + 1ULL)
                    << MMU_PGD_SHIFT;
                if (next <= va || next >= area->end) break;
                va = next;
                continue;
            }
            uint64_t* pud = physical_to_kernel(pte_to_paddr(pte0));
            uint64_t pte1 = pud[pud_index(va)];
            if (!is_table(pte1)) {
                uintptr_t next = ((va >> MMU_PUD_SHIFT) + 1ULL)
                    << MMU_PUD_SHIFT;
                if (next <= va || next >= area->end) break;
                va = next;
                continue;
            }
            uint64_t* pmd = physical_to_kernel(pte_to_paddr(pte1));
            uint64_t pte2 = pmd[pmd_index(va)];
            uintptr_t pmd_end = ((va >> MMU_PMD_SHIFT) + 1ULL) << MMU_PMD_SHIFT;
            if (!is_table(pte2)) {
                if (pmd_end <= va || pmd_end >= area->end) break;
                va = pmd_end;
                continue;
            }

            uint64_t* parent_l3 = physical_to_kernel(pte_to_paddr(pte2));
            uintptr_t slice_end = (pmd_end > va && pmd_end < area->end)
                ? pmd_end : area->end;
            unsigned int start_i = pte_index(va);
            unsigned int end_i = start_i
                + (unsigned int)((slice_end - va) >> MMU_PTE_SHIFT);

            // Count present private user pages in this 2 MiB slice (hot in L1).
            uint64_t n_priv = 0;
            for (unsigned int i = start_i; i < end_i; i++) {
                uint64_t pte = parent_l3[i];
                if ((pte & (PTE_VALID | PTE_USER)) == (PTE_VALID | PTE_USER)
                    && (pte & PTE_BACKING_MASK) == PTE_BACKING_PRIVATE) {
                    n_priv++;
                }
            }
            if (n_priv == 0) {
                va = slice_end;
                continue;
            }

            // Allocate child L3 table once for this entire 2 MiB slice.
            uint64_t* child_l3 = walk_l3_table(child->pgd, va, 1);
            if (!child_l3) goto out;

            if (vm_quota_resident_acquire_batch(&child->vm, n_priv)
                != NEVA_STATUS_OK) {
                goto out;
            }
            if (committed
                && vm_quota_transfer_to_cow_batch(&child->vm, n_priv)
                       != NEVA_STATUS_OK) {
                vm_quota_resident_release_batch(&child->vm, n_priv);
                goto out;
            }

            uint64_t done = 0;
            uint16_t first_w = MMU_PTE_PER_TABLE;
            uint16_t last_w = 0;
            for (unsigned int i = start_i; i < end_i; i++) {
                uint64_t pte = parent_l3[i];
                if ((pte & (PTE_VALID | PTE_USER)) != (PTE_VALID | PTE_USER)
                    || (pte & PTE_BACKING_MASK) != PTE_BACKING_PRIVATE) {
                    continue;
                }
                uint64_t flags = pte & ~PTE_OUTPUT_ADDRESS_MASK;
                uintptr_t src_paddr = pte_to_paddr(pte);
                int need_cow = (flags & PTE_RO) == 0;
                if (need_cow) flags |= PTE_RO | PTE_SW_COW;

                if (!user_mapping_matches_area_direct(area, flags)
                    || (child_l3[i] & PTE_VALID) != 0
                    || vm_failure_test_should_fail(VM_FAILURE_FRAME_REFERENCE)
                    || pmm_frame_share(src_paddr, committed) < 0) {
                    uint64_t unused = n_priv - done;
                    if (committed) {
                        vm_quota_restore_from_cow_batch(&child->vm, unused);
                    }
                    vm_quota_resident_release_batch(&child->vm, unused);
                    goto out;
                }
                child_l3[i] = make_page_entry(src_paddr, flags);
                done++;
                if (need_cow && area_writable) {
                    if (first_w == MMU_PTE_PER_TABLE) first_w = (uint16_t)i;
                    last_w = (uint16_t)i;
                }
            }
            if (first_w < MMU_PTE_PER_TABLE) {
                if (writable_slice_count < FORK_WRITABLE_SLICE_MAX) {
                    writable_slices[writable_slice_count++] =
                        (ForkWritableSlice){
                            .parent_l3 = parent_l3,
                            .first_pte = first_w,
                            .last_pte = last_w,
                        };
                } else {
                    slices_overflow = 1;
                }
            }
            va = slice_end;
        }
    }

    // Commit point: every child PTE and retained page succeeded. Downgrade
    // writable parent PTEs directly (allocation-free, cannot fail).
    int downgraded = 0;
    if (!slices_overflow) {
        for (uint32_t s = 0; s < writable_slice_count; s++) {
            uint64_t* parent_l3 = writable_slices[s].parent_l3;
            for (uint32_t i = writable_slices[s].first_pte;
                 i <= writable_slices[s].last_pte; i++) {
                uint64_t pte = parent_l3[i];
                if ((pte & (PTE_VALID | PTE_USER)) == (PTE_VALID | PTE_USER)
                    && (pte & PTE_BACKING_MASK) == PTE_BACKING_PRIVATE
                    && (pte & PTE_RO) == 0) {
                    parent_l3[i] = pte | PTE_RO | PTE_SW_COW;
                    downgraded = 1;
                }
            }
        }
    } else {
        for (const VmArea* area = child->vm.areas.head; area;
             area = area->next) {
            if (area->kind == VM_AREA_GUARD
                || (area->map_flags & VM_MAP_PRIVATE) == 0
                || (area->prot & VM_PROT_WRITE) == 0) {
                continue;
            }
            uintptr_t va = area->start;
            while (va < area->end) {
                uint64_t* parent_l3 = walk_l3_table(parent->pgd, va, 0);
                uintptr_t pmd_end = ((va >> MMU_PMD_SHIFT) + 1ULL)
                    << MMU_PMD_SHIFT;
                uintptr_t slice_end = (pmd_end > va && pmd_end < area->end)
                    ? pmd_end : area->end;
                if (parent_l3) {
                    unsigned int start_i = pte_index(va);
                    unsigned int end_i = start_i
                        + (unsigned int)((slice_end - va) >> MMU_PTE_SHIFT);
                    for (unsigned int i = start_i; i < end_i; i++) {
                        uint64_t pte = parent_l3[i];
                        if ((pte & (PTE_VALID | PTE_USER))
                                == (PTE_VALID | PTE_USER)
                            && (pte & PTE_BACKING_MASK) == PTE_BACKING_PRIVATE
                            && (pte & PTE_RO) == 0) {
                            parent_l3[i] = pte | PTE_RO | PTE_SW_COW;
                            downgraded = 1;
                        }
                    }
                }
                va = slice_end;
            }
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

// ============================================================================
// Address Space Teardown
// ============================================================================

void mmu_destroy_user_mapping(AddressSpace* as) {
    if (!as || as == &kernel_as || as == &kernel_mappings || !as->pgd) return;

    if (as->asid != 0) {
        mmu_tlb_invalidate_address_space(as);
    }

    unsigned int pgd_limit = pgd_index(USER_STACK_TOP - 1U) + 1U;
    if (pgd_limit > MMU_PTE_PER_TABLE) pgd_limit = MMU_PTE_PER_TABLE;

    const VmArea* area_cursor = as->vm.areas.head;
    uint64_t resident_total = 0;

    for (unsigned int pgd_i = 0; pgd_i < pgd_limit; pgd_i++) {
        uint64_t pgd_entry = as->pgd[pgd_i];
        if (!is_table(pgd_entry)) continue;

        uint64_t* pud = physical_to_kernel(pte_to_paddr(pgd_entry));
        for (unsigned int pud_i = 0; pud_i < MMU_PTE_PER_TABLE; pud_i++) {
            if (!is_table(pud[pud_i])) continue;
            uint64_t* pmd = physical_to_kernel(pte_to_paddr(pud[pud_i]));

            for (unsigned int pmd_i = 0; pmd_i < MMU_PTE_PER_TABLE; pmd_i++) {
                uint64_t pmd_entry = pmd[pmd_i];
                if (is_block(pmd_entry)) {
                    if (pmd_entry & PTE_USER) {
                        uintptr_t base_pa = pte_to_paddr(pmd_entry)
                            & ~(MMU_PMD_SIZE - 1ULL);
                        uint64_t flags = pmd_entry & ~PTE_OUTPUT_ADDRESS_MASK;
                        pmd[pmd_i] = 0;
                        release_block_2m_frames(base_pa, flags);
                        if ((flags & PTE_BACKING_MASK) != PTE_BACKING_DEVICE) {
                            resident_total += MMU_PTE_PER_TABLE;
                        }
                    }
                    continue;
                }
                if (!is_table(pmd_entry)) continue;
                uint64_t* pte_table = physical_to_kernel(
                    pte_to_paddr(pmd_entry));
                uintptr_t pmd_va = ((uintptr_t)pgd_i << MMU_PGD_SHIFT)
                    | ((uintptr_t)pud_i << MMU_PUD_SHIFT)
                    | ((uintptr_t)pmd_i << MMU_PMD_SHIFT);

                // Tally committed private pages in this L3 slice and restore
                // commit credits BEFORE releasing any of its frames to PMM.
                uint64_t l3_demat = 0;
                for (unsigned int pte_i = 0; pte_i < MMU_PTE_PER_TABLE;
                     pte_i++) {
                    uint64_t pte = pte_table[pte_i];
                    if ((pte & (PTE_VALID | PTE_USER))
                            != (PTE_VALID | PTE_USER)
                        || (pte & PTE_BACKING_MASK) != PTE_BACKING_PRIVATE) {
                        continue;
                    }
                    uintptr_t vaddr = pmd_va
                        | ((uintptr_t)pte_i << MMU_PTE_SHIFT);
                    while (area_cursor && area_cursor->end <= vaddr) {
                        area_cursor = area_cursor->next;
                    }
                    if (area_cursor && vaddr >= area_cursor->start
                        && vaddr < area_cursor->end
                        && vm_area_counts_commit(area_cursor)) {
                        l3_demat++;
                    }
                }
                if (l3_demat != 0) {
                    vm_quota_dematerialize_batch(&as->vm, l3_demat);
                }

                for (unsigned int pte_i = 0; pte_i < MMU_PTE_PER_TABLE;
                     pte_i++) {
                    uint64_t pte = pte_table[pte_i];
                    if ((pte & (PTE_VALID | PTE_USER))
                        != (PTE_VALID | PTE_USER)) {
                        continue;
                    }
                    uintptr_t paddr = pte_to_paddr(pte);
                    if ((pte & PTE_BACKING_MASK) != PTE_BACKING_DEVICE) {
                        resident_total++;
                    }
                    pte_table[pte_i] = 0;
                    mapping_frame_release(paddr, pte);
                }
                pmm_free_page(kernel_to_physical(pte_table));
            }
            pmm_free_page(kernel_to_physical(pmd));
        }
        pmm_free_page(kernel_to_physical(pud));
        as->pgd[pgd_i] = 0;
    }

    uint64_t retained_demat = 0;
    for (const VmRetainedPage* page = as->vm.retained_pages;
         page; page = page->next) {
        if (page->state == VM_PAGE_RETAINED && page->physical_address != 0) {
            const VmArea* area = vm_area_find(&as->vm.areas,
                                              page->virtual_address);
            if (area && vm_area_counts_commit(area)) retained_demat++;
        }
    }
    if (retained_demat != 0) {
        vm_quota_dematerialize_batch(&as->vm, retained_demat);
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
            resident_total++;
            (void)pmm_frame_mapping_release(physical);
        }
    }

    if (resident_total != 0) {
        vm_quota_resident_release_batch(&as->vm, resident_total);
    }
}

// ============================================================================
// TLB Maintenance
// ============================================================================

void mmu_sync_instruction_page(uintptr_t paddr) {
    arch_mmu_sync_instruction_page((uintptr_t)physical_to_kernel(paddr),
                                   MMU_PAGE_SIZE);
}

void mmu_tlb_invalidate_all(void) {
    address_space_arch_invalidate_all();
}

void mmu_tlb_invalidate_page(AddressSpace* as, uintptr_t vaddr) {
    if (!as) return;
    if (as == &kernel_as || as == &kernel_mappings) {
        address_space_arch_invalidate_global_page(vaddr);
        return;
    }
    (void)asid_invalidate_page(as, vaddr);
}

void mmu_tlb_invalidate_address_space(AddressSpace* as) {
    if (as && as != &kernel_as) (void)asid_invalidate_space(as);
}

// ============================================================================
// MMU Enable
// ============================================================================

void mmu_enable(AddressSpace* as) {
    if (!as || !as->pgd) return;

    if (arch_mmu_enable(as->asid, as->pgd_physical,
                        kernel_mappings.pgd_physical)) {
        LOG_INFO0("MMU: PAN enabled.\n");
    } else {
        LOG_WARN0("MMU: PAN unavailable on this CPU.\n");
    }
}

void mmu_enable_secondary(void) {
    (void)arch_mmu_enable(kernel_as.asid, kernel_as.pgd_physical,
                          kernel_mappings.pgd_physical);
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
}

// ============================================================================
// Initialization
// ============================================================================

static int map_kernel_block_1g(AddressSpace* as, uintptr_t vaddr,
                               uintptr_t paddr, uint64_t flags) {
    if (!as || !as->pgd || (vaddr & (MMU_PUD_SIZE - 1ULL)) != 0
        || (paddr & (MMU_PUD_SIZE - 1ULL)) != 0) {
        return -1;
    }
    uint64_t pte0 = as->pgd[pgd_index(vaddr)];
    uint64_t* pud;
    if (is_table(pte0)) {
        pud = physical_to_kernel(pte_to_paddr(pte0));
    } else if (pte0 == 0) {
        pud = alloc_table();
        if (!pud) return -1;
        as->pgd[pgd_index(vaddr)] = make_table_entry(kernel_to_physical(pud));
    } else {
        return -1;
    }
    uint64_t* entry = &pud[pud_index(vaddr)];
    if (*entry & PTE_VALID) return -1;
    *entry = make_block_entry(paddr, flags);
    return 0;
}

static int map_kernel_block_2m(AddressSpace* as, uintptr_t vaddr,
                               uintptr_t paddr, uint64_t flags) {
    if (!as || !as->pgd || (vaddr & (MMU_PMD_SIZE - 1ULL)) != 0
        || (paddr & (MMU_PMD_SIZE - 1ULL)) != 0) {
        return -1;
    }
    uint64_t* entry = walk_pmd_entry(as->pgd, vaddr, 1);
    if (!entry || (*entry & PTE_VALID)) return -1;
    *entry = make_block_entry(paddr, flags);
    return 0;
}

static int direct_block_is_plain_rw(uintptr_t pa, size_t block_bytes,
                                    uintptr_t image, uintptr_t physical_end,
                                    const BootMemoryMap* memory) {
    if (block_bytes == 0 || pa > UINTPTR_MAX - block_bytes) return 0;
    uintptr_t block_end = pa + block_bytes;
    if (pa < physical_end && block_end > image) return 0;
    for (size_t i = 0; i < memory->reserved_count; i++) {
        BootRamRange r = memory->reserved[i];
        if (pa < r.base + r.size && block_end > r.base) return 0;
    }
    return 1;
}

static void map_kernel_range(uintptr_t va, uintptr_t pa, size_t bytes,
                             uint64_t flags) {
    extern char __cpu_stack_slots_start[], __end[];
    uintptr_t stack_slots = kernel_image_to_physical(__cpu_stack_slots_start);
    uintptr_t image_end = kernel_image_to_physical(__end);
    for (size_t offset = 0; offset < bytes; offset += MMU_PAGE_SIZE) {
        uintptr_t physical = pa + offset;
        if (physical >= stack_slots && physical < image_end
            && (physical - stack_slots) % CPU_BOOT_STACK_STRIDE
                   < MMU_PAGE_SIZE) {
            continue;
        }
        if (mmu_map_page(&kernel_mappings, va + offset, pa + offset, flags) < 0)
            panic_now("kernel-mapping-allocation");
    }
}

void mmu_init(uintptr_t ram_base, size_t ram_size) {
    BootMemoryMap memory = { .banks = { { ram_base, ram_size } },
                             .bank_count = 1 };
    mmu_init_boot_map(&memory);
}

void mmu_init_boot_map(const BootMemoryMap* memory) {
    asid_pool_init(&kernel_as);
    vm_area_pool_init();
    kernel_as.pgd = alloc_table();
    kernel_as.pgd_physical = kernel_to_physical(kernel_as.pgd);
    kernel_mappings.pgd = alloc_table();
    kernel_mappings.pgd_physical = kernel_to_physical(kernel_mappings.pgd);
    if (!kernel_as.pgd || !kernel_mappings.pgd) {
        panic_now("kernel-root-allocation");
    }
    vm_address_state_init(&kernel_as.vm);

    extern char __text_start[], __text_end[], __rodata_end[], __end[];
    uintptr_t text = (uintptr_t)__text_start;
    uintptr_t text_end = (uintptr_t)__text_end;
    uintptr_t ro_end = (uintptr_t)__rodata_end;
    uintptr_t end = (uintptr_t)__end;
    uintptr_t physical_end = kernel_image_to_physical(__end);
    uintptr_t physical_text_end = kernel_image_to_physical(__text_end);
    uintptr_t physical_ro_end = kernel_image_to_physical(__rodata_end);
    uintptr_t image = kernel_image_to_physical((void*)KERNEL_IMAGE_BASE);
    int contained = 0;
    uint64_t direct_1g_blocks = 0;
    uint64_t direct_2m_blocks = 0;
    for (size_t bank = 0; bank < memory->bank_count; bank++) {
        uintptr_t begin = memory->banks[bank].base;
        uintptr_t limit = begin + memory->banks[bank].size;
        if (image >= begin && physical_end <= limit) contained = 1;
        uintptr_t pa = (begin + 4095) & ~4095UL;
        while (pa <= limit && limit - pa >= MMU_PAGE_SIZE) {
            uintptr_t va = KERNEL_DIRECT_BASE + pa;
            if ((pa & (MMU_PUD_SIZE - 1ULL)) == 0
                && (va & (MMU_PUD_SIZE - 1ULL)) == 0
                && limit - pa >= MMU_PUD_SIZE
                && direct_block_is_plain_rw(pa, MMU_PUD_SIZE, image,
                                            physical_end, memory)) {
                if (map_kernel_block_1g(&kernel_mappings, va, pa,
                                        PTE_KERNEL_RW) < 0) {
                    panic_now("kernel-mapping-allocation");
                }
                direct_1g_blocks++;
                pa += MMU_PUD_SIZE;
                continue;
            }
            if ((pa & (MMU_PMD_SIZE - 1ULL)) == 0
                && (va & (MMU_PMD_SIZE - 1ULL)) == 0
                && limit - pa >= MMU_PMD_SIZE
                && direct_block_is_plain_rw(pa, MMU_PMD_SIZE, image,
                                            physical_end, memory)) {
                if (map_kernel_block_2m(&kernel_mappings, va, pa,
                                        PTE_KERNEL_RW) < 0) {
                    panic_now("kernel-mapping-allocation");
                }
                direct_2m_blocks++;
                pa += MMU_PMD_SIZE;
                continue;
            }
            int reserved = 0;
            if (pa < image || pa >= physical_end) {
                for (size_t i = 0; i < memory->reserved_count; i++) {
                    BootRamRange r = memory->reserved[i];
                    if (pa < r.base + r.size && pa + MMU_PAGE_SIZE > r.base) {
                        reserved = 1;
                        break;
                    }
                }
            }
            if (!reserved) {
                uint64_t flags = pa >= image && pa < physical_ro_end
                    ? PTE_KERNEL_RO : PTE_KERNEL_RW;
                map_kernel_range(va, pa, MMU_PAGE_SIZE, flags);
            }
            pa += MMU_PAGE_SIZE;
        }
    }
    LOG_INFO_U("MMU: direct map 1GiB blocks=", direct_1g_blocks);
    LOG_INFO_U("MMU: direct map 2MiB blocks=", direct_2m_blocks);
    if (!contained) panic_now("image-outside-ram");
    map_kernel_range(KERNEL_IMAGE_BASE, image, text - KERNEL_IMAGE_BASE,
                     PTE_KERNEL_RO);
    map_kernel_range(text, kernel_image_to_physical(__text_start),
                     text_end - text, PTE_KERNEL_RX);
    map_kernel_range(text_end, physical_text_end, ro_end - text_end,
                     PTE_KERNEL_RO);
    map_kernel_range(ro_end, physical_ro_end, end - ro_end, PTE_KERNEL_RW);

    const KernelPlatform* platform = kernel_platform();
    map_kernel_range(KERNEL_MMIO_BASE + platform->uart, platform->uart,
                     0x1000, PTE_DEVICE);
    if (platform->rtc != 0) {
        map_kernel_range(KERNEL_MMIO_BASE + platform->rtc, platform->rtc,
                         0x1000, PTE_DEVICE);
    }
    map_kernel_range(KERNEL_MMIO_BASE + platform->gicd, platform->gicd,
                     platform->gicd_size, PTE_DEVICE);
    map_kernel_range(KERNEL_MMIO_BASE + platform->gicr, platform->gicr,
                     platform->gicr_size, PTE_DEVICE);
    const PlatformDevice* device = kernel_platform_device();
    if (device) {
        map_kernel_range(KERNEL_MMIO_BASE + device->mmio_base,
                         device->mmio_base, PAGE_SIZE, PTE_DEVICE);
    }
    if (platform->extra_mmio_size > 0) {
        map_kernel_range(KERNEL_MMIO_BASE + platform->extra_mmio_base,
                         platform->extra_mmio_base, platform->extra_mmio_size,
                         PTE_DEVICE);
    }
#if NEVA_USB_PROBE || NEVA_USB_SERVICE
    size_t usb_count;
    const UsbMmioRange* usb_ranges = kernel_usb_ranges(&usb_count);
    for (size_t i = 0; i < usb_count; i++) {
        map_kernel_range(KERNEL_MMIO_BASE + usb_ranges[i].base,
                         usb_ranges[i].base, usb_ranges[i].bytes, PTE_DEVICE);
    }
#endif
    if (vm_quota_system_init(pmm_total_count(), pmm_free_count())
        != NEVA_STATUS_OK) {
        panic_now("vm-system-reserve");
    }
    mmu_enable(&kernel_as);
    LOG_INFO0("MMU: Enabled (shared high TTBR1, empty TTBR0, caches on).\n");
}

int mmu_verify_kernel_layout(void) {
    ArchMmuLayoutSnapshot snap;
    arch_mmu_read_layout(&snap);
    if (snap.lower_root_physical != kernel_as.pgd_physical
        || snap.upper_root_physical != kernel_mappings.pgd_physical
        || snap.stack_pointer < KERNEL_IMAGE_BASE
        || snap.vector_base < KERNEL_IMAGE_BASE
        || !snap.wxn_enabled || !table_is_empty(kernel_as.pgd)) {
        return -1;
    }
    uint8_t value;
    if (fault_access_load_u8(
            (const uint8_t*)kernel_image_to_physical((void*)KERNEL_IMAGE_BASE),
            &value) != -1
        || fault_access_load_u8(
            (const uint8_t*)kernel_platform()->uart, &value) != -1) {
        return -1;
    }
    extern char __text_start[], __text_end[], __cpu_stack_slots_start[];
    uintptr_t guard = (uintptr_t)__cpu_stack_slots_start
        + cpulocal_get()->cpu_id * CPU_BOOT_STACK_STRIDE;
    if (fault_access_load_u8((const uint8_t*)guard, &value) != -1
        || fault_access_load_u8(
            physical_to_kernel(kernel_image_to_physical((void*)guard)),
            &value) != -1) {
        return -1;
    }
    uintptr_t protected[] = {
        (uintptr_t)__text_start, (uintptr_t)__text_end,
        (uintptr_t)physical_to_kernel(kernel_image_to_physical(__text_start)),
        (uintptr_t)physical_to_kernel(kernel_image_to_physical(__text_end)),
    };
    for (size_t i = 0; i < sizeof(protected) / sizeof(protected[0]); i++) {
        if (fault_access_load_u8((const uint8_t*)protected[i], &value) < 0
            || fault_access_store_u8((uint8_t*)protected[i], value) != -1) {
            return -1;
        }
    }
    return 0;
}
