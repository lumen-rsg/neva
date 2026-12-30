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

// ============================================================================
// Internal State
// ============================================================================

static AddressSpace kernel_as = { 0 }; // Empty TTBR0 for idle/kernel threads.
static AddressSpace kernel_mappings = { 0 }; // Shared TTBR1, never process-owned.
static SpinLock g_kernel_mmu_lock = { 0 };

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

static inline uint64_t make_table_entry(uintptr_t paddr) {
    return PTE_VALID | PTE_TABLE | paddr;
}

static inline uint64_t make_block_entry(uintptr_t paddr, uint64_t flags) {
    // ARMv8-A spec: L1 (1 GiB) and L2 (2 MiB) block descriptors have bit[1]=0.
    return (flags & ~PTE_TABLE) | paddr;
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

    uint64_t* table = physical_to_kernel(paddr);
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
        pud = physical_to_kernel(pte_to_paddr(pte0));
    } else if (pte0 == 0 && alloc) {
        pud = alloc_table();
        if (!pud) return NULL;
        pgd[pgd_index(vaddr)] = make_table_entry(kernel_to_physical(pud));
    } else {
        return NULL;
    }

    // Level 1: PUD → PMD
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

    // Level 2: PMD → PTE table
    uint64_t pte2 = pmd[pmd_index(vaddr)];
    uint64_t* pte_table;
    if (is_table(pte2)) {
        pte_table = physical_to_kernel(pte_to_paddr(pte2));
    } else if (pte2 == 0 && alloc) {
        pte_table = alloc_table();
        if (!pte_table) return NULL;
        pmd[pmd_index(vaddr)] = make_table_entry(kernel_to_physical(pte_table));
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
        arch_mmu_publish_pte();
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

void mmu_remap_private_range(AddressSpace* as, uintptr_t start,
                             uintptr_t end, VmProt prot) {
    if (!as || !as->pgd || start >= end) return;
    start &= ~((uintptr_t)MMU_PAGE_SIZE - 1);
    uintptr_t pending[4];
    uint32_t pending_count = 0U;
    int flush_asid = 0;
    uint64_t memory_type_mask = 7ULL << 2;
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
            if (*pte & PTE_VALID) {
                uintptr_t paddr = pte_to_paddr(*pte);
                uint64_t old_flags = *pte & ~0x0000FFFFFFFFF000ULL;
                uint64_t new_flags = mmu_private_page_flags(paddr, prot);
                if ((old_flags & PTE_BACKING_MASK) == (new_flags & PTE_BACKING_MASK)
                    && user_mapping_matches_area(as, va, new_flags)) {
                    if ((prot & VM_PROT_EXEC) != 0) {
                        mmu_sync_instruction_page(paddr);
                    }
                    uint64_t new_pte = make_page_entry(paddr, new_flags);
                    if ((*pte & memory_type_mask) != (new_pte & memory_type_mask)) {
                        // Break-before-make when memory type attributes differ.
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
        arch_mmu_publish_pte();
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
    int account_resident = (flags & PTE_USER) != 0
        && (flags & PTE_BACKING_MASK) != PTE_BACKING_DEVICE
        && as != &kernel_as;
    if (account_resident
        && (flags & PTE_BACKING_MASK) == PTE_BACKING_PRIVATE) {
        vm_quota_dematerialize(&as->vm, vaddr);
    }
    *pte = 0;
    // A frame may become reusable only after every participating CPU has
    // discarded this address-space-qualified translation.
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
} MmuUnmapBatchEntry;

static void flush_unmap_batch(AddressSpace* as, MmuUnmapBatchEntry* batch,
                              uint32_t* count) {
    uint32_t n = *count;
    if (n == 0U) return;
    if (n > 4U) {
        mmu_tlb_invalidate_address_space(as);
    } else {
        for (uint32_t i = 0; i < n; i++) {
            mmu_tlb_invalidate_page(as, batch[i].vaddr);
        }
    }
    for (uint32_t i = 0; i < n; i++) {
        mapping_frame_release(batch[i].paddr, batch[i].flags);
        if ((batch[i].flags & PTE_USER) != 0
            && (batch[i].flags & PTE_BACKING_MASK) != PTE_BACKING_DEVICE
            && as != &kernel_as) {
            vm_quota_resident_release(&as->vm);
        }
    }
    *count = 0U;
}

void mmu_unmap_range(AddressSpace* as, uintptr_t start, uintptr_t end) {
    if (!as || !as->pgd || start >= end) return;
    start &= ~((uintptr_t)MMU_PAGE_SIZE - 1);
    MmuUnmapBatchEntry batch[MMU_UNMAP_BATCH_MAX];
    uint32_t batch_count = 0U;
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
            if (*pte & PTE_VALID) {
                uintptr_t paddr = pte_to_paddr(*pte);
                uint64_t flags = *pte & ~0x0000FFFFFFFFF000ULL;
                if ((flags & PTE_USER) != 0
                    && (flags & PTE_BACKING_MASK) == PTE_BACKING_PRIVATE
                    && as != &kernel_as) {
                    vm_quota_dematerialize(&as->vm, va);
                }
                *pte = 0;
                batch[batch_count++] = (MmuUnmapBatchEntry){
                    .paddr = paddr,
                    .flags = flags,
                    .vaddr = va,
                };
                if (batch_count == MMU_UNMAP_BATCH_MAX) {
                    flush_unmap_batch(as, batch, &batch_count);
                }
            }
            uintptr_t next = va + MMU_PAGE_SIZE;
            if (next <= va) {
                flush_unmap_batch(as, batch, &batch_count);
                return;
            }
            va = next;
        }
    }
    flush_unmap_batch(as, batch, &batch_count);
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

#define MMU_PRUNE_BATCH_MAX 64U

static void flush_pruned_tables(AddressSpace* as, uintptr_t* batch,
                                size_t* count) {
    if (*count == 0U) return;
    // Complete ASID-qualified TLB/walk-cache shootdown before returning any
    // pruned page-table frames to PMM so peer CPUs cannot walk reallocated RAM.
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

    uintptr_t va = start & ~((uintptr_t)MMU_PAGE_SIZE - 1);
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
            if (table_is_empty(pud)) {
                uintptr_t pud_pa = kernel_to_physical(pud);
                as->pgd[pgd_i] = 0;
                record_pruned_table(as, pruned, &pruned_count, pud_pa);
                uintptr_t next = ((va >> MMU_PGD_SHIFT) + 1ULL) << MMU_PGD_SHIFT;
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

        uintptr_t pmd_base = va & ~(((uintptr_t)1ULL << MMU_PMD_SHIFT) - 1U);
        uintptr_t pmd_end = pmd_base + ((uintptr_t)1ULL << MMU_PMD_SHIFT);
        if (pte_table && table_is_empty(pte_table)
            && !vm_retained_has_in_range(&as->vm, pmd_base, pmd_end)) {
            uintptr_t pte_pa = kernel_to_physical(pte_table);
            pmd[pmd_i] = 0;
            record_pruned_table(as, pruned, &pruned_count, pte_pa);
        }
        if (table_is_empty(pmd)) {
            uintptr_t pmd_pa = kernel_to_physical(pmd);
            pud[pud_i] = 0;
            record_pruned_table(as, pruned, &pruned_count, pmd_pa);
        }
        if (table_is_empty(pud)) {
            uintptr_t pud_pa = kernel_to_physical(pud);
            as->pgd[pgd_i] = 0;
            record_pruned_table(as, pruned, &pruned_count, pud_pa);
        }

        uintptr_t next = ((va >> MMU_PMD_SHIFT) + 1) << MMU_PMD_SHIFT;
        if (next <= va) break;
        va = next;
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
            | (vaddr & mask & ~((uintptr_t)MMU_PAGE_SIZE - 1));
    }
    if (!is_table(pte1)) return 0;

    uint64_t* pmd = physical_to_kernel(pte_to_paddr(pte1));
    uint64_t pte2 = pmd[pmd_index(vaddr)];
    if (is_block(pte2)) {
        uintptr_t mask = (1ULL << MMU_PMD_SHIFT) - 1ULL;
        return (pte_to_paddr(pte2) & ~mask)
            | (vaddr & mask & ~((uintptr_t)MMU_PAGE_SIZE - 1));
    }
    if (!is_table(pte2)) return 0;

    uint64_t* pte_table = physical_to_kernel(pte_to_paddr(pte2));
    uint64_t pte3 = pte_table[pte_index(vaddr)];
    if (!(pte3 & PTE_VALID)) return 0;

    return pte_to_paddr(pte3);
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
        } else if (!write_access || (*pte & PTE_RO) == 0) {
            uintptr_t page_paddr = pte_to_paddr(*pte);
            if (pmm_frame_pin(page_paddr) == 0) {
                *out_paddr = page_paddr + (vaddr & (MMU_PAGE_SIZE - 1));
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
        || (vaddr & (MMU_PAGE_SIZE - 1)) != 0
        || (replacement_paddr & (MMU_PAGE_SIZE - 1)) != 0
        || (new_flags & PTE_BACKING_MASK) != PTE_BACKING_PRIVATE
        || !user_mapping_matches_area(as, vaddr, new_flags)) {
        return -1;
    }
    uint64_t* pte = walk_table(as->pgd, vaddr, 0);
    if (!pte || (*pte & PTE_VALID) == 0 || (*pte & PTE_USER) == 0
        || (*pte & PTE_BACKING_MASK) != PTE_BACKING_VM_OBJECT
        || pte_to_paddr(*pte) != expected_vmo_paddr) {
        return -1;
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

int mmu_map_kernel_mmio(uintptr_t physical_base, size_t byte_length) {
    if (!kernel_mappings.pgd || byte_length == 0) return -1;
    uintptr_t start = physical_base & ~((uintptr_t)MMU_PAGE_SIZE - 1);
    size_t offset = (size_t)(physical_base - start);
    if (offset > SIZE_MAX - byte_length) return -1;
    size_t span = offset + byte_length;
    if (span > SIZE_MAX - (MMU_PAGE_SIZE - 1)) return -1;
    size_t aligned = (span + MMU_PAGE_SIZE - 1) & ~(size_t)(MMU_PAGE_SIZE - 1);
    if (aligned == 0 || aligned > UINTPTR_MAX - start) return -1;

    uint64_t flags = spinlock_acquire_irqsave(&g_kernel_mmu_lock);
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
    spinlock_release(&g_kernel_mmu_lock);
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
    as->pgd_physical = kernel_to_physical(as->pgd);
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
    if (!as || as == &kernel_as || as == &kernel_mappings) return NEVA_STATUS_INVALID_ARGUMENT;
    NevaStatus status = vm_address_begin_destroy(&as->vm);
    if (status != NEVA_STATUS_OK) return status;

    // A tag cannot be recycled while installed remotely, even if a caller
    // violates the scheduler's detach-before-destroy contract.
    if (as->asid != 0) {
        status = asid_retire(as);
        if (status != NEVA_STATUS_OK) return status;
    }

    // Destruction exclusion must precede both data-frame and page-table reuse.
    mmu_destroy_user_mapping(as);
    if (as->pgd) {
        pmm_free_page(kernel_to_physical(as->pgd));
        as->pgd = NULL;
        as->pgd_physical = 0;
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

        uint64_t* pud = physical_to_kernel(pte_to_paddr(pgd_entry));
        for (int pud_i = 0; pud_i < MMU_PTE_PER_TABLE; pud_i++) {
            if (!is_table(pud[pud_i])) continue;
            uint64_t* pmd = physical_to_kernel(pte_to_paddr(pud[pud_i]));

            for (int pmd_i = 0; pmd_i < MMU_PTE_PER_TABLE; pmd_i++) {
                if (!is_table(pmd[pmd_i])) continue;
                uint64_t* pte_table = physical_to_kernel(pte_to_paddr(pmd[pmd_i]));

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
    int downgraded = 0;
    for (int pgd_i = 0; pgd_i < MMU_PTE_PER_TABLE; pgd_i++) {
        uint64_t pgd_entry = parent->pgd[pgd_i];
        if (!is_table(pgd_entry)) continue;
        uint64_t* pud = physical_to_kernel(pte_to_paddr(pgd_entry));
        for (int pud_i = 0; pud_i < MMU_PTE_PER_TABLE; pud_i++) {
            if (!is_table(pud[pud_i])) continue;
            uint64_t* pmd = physical_to_kernel(pte_to_paddr(pud[pud_i]));
            for (int pmd_i = 0; pmd_i < MMU_PTE_PER_TABLE; pmd_i++) {
                if (!is_table(pmd[pmd_i])) continue;
                uint64_t* pte_table = physical_to_kernel(pte_to_paddr(pmd[pmd_i]));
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
                    downgraded = 1;
                }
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

// Free user-mapped physical pages in the lower half of the address space.
//
// TTBR0 subtrees are wholly owned by the address space. TTBR1 is not reachable
// through this root and cannot be reclaimed during fork/exec/exit rollback.
void mmu_destroy_user_mapping(AddressSpace* as) {
    if (!as || as == &kernel_as || as == &kernel_mappings || !as->pgd) return;

    // Every caller has already detached this single-threaded address space
    // from all CPUs. Invalidate its ASID once before clearing entries; with no
    // active TTBR0 reference, no CPU can refill a translation afterward.
    mmu_tlb_invalidate_address_space(as);

    for (int pgd_i = 0; pgd_i < MMU_PTE_PER_TABLE; pgd_i++) {
        uint64_t pgd_entry = as->pgd[pgd_i];
        if (!is_table(pgd_entry)) continue;


        uint64_t* pud = physical_to_kernel(pte_to_paddr(pgd_entry));

        for (int pud_i = 0; pud_i < MMU_PTE_PER_TABLE; pud_i++) {
            if (!is_table(pud[pud_i])) continue;
            uint64_t* pmd = physical_to_kernel(pte_to_paddr(pud[pud_i]));

            for (int pmd_i = 0; pmd_i < MMU_PTE_PER_TABLE; pmd_i++) {
                if (!is_table(pmd[pmd_i])) continue;
                uint64_t* pte_table = physical_to_kernel(pte_to_paddr(pmd[pmd_i]));

                for (int pte_i = 0; pte_i < MMU_PTE_PER_TABLE; pte_i++) {
                    if (!(pte_table[pte_i] & PTE_VALID)) continue;

                    if (pte_table[pte_i] & PTE_USER) {
                        uintptr_t paddr = pte_to_paddr(pte_table[pte_i]);
                        uint64_t pte = pte_table[pte_i];
                        int account = (pte & PTE_BACKING_MASK) != PTE_BACKING_DEVICE;
                        uintptr_t vaddr = ((uintptr_t)pgd_i << MMU_PGD_SHIFT)
                            | ((uintptr_t)pud_i << MMU_PUD_SHIFT)
                            | ((uintptr_t)pmd_i << MMU_PMD_SHIFT)
                            | ((uintptr_t)pte_i << MMU_PTE_SHIFT);
                        if (account) vm_quota_dematerialize(&as->vm, vaddr);
                        pte_table[pte_i] = 0; // Clear the entry
                        mapping_frame_release(paddr, pte);
                        if (account) vm_quota_resident_release(&as->vm);
                    }
                }

                // For non-shared subtrees, free the PTE table page
                pmm_free_page(kernel_to_physical(pte_table));
            }
            pmm_free_page(kernel_to_physical(pmd));
        }
        pmm_free_page(kernel_to_physical(pud));
        as->pgd[pgd_i] = 0;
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
    arch_mmu_sync_instruction_page((uintptr_t)physical_to_kernel(paddr), MMU_PAGE_SIZE);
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

    if (arch_mmu_enable(as->asid, as->pgd_physical, kernel_mappings.pgd_physical)) {
        LOG_INFO0("MMU: PAN enabled.\n");
    } else {
        LOG_WARN0("MMU: PAN unavailable on this CPU.\n");
    }
}

// Enable MMU on a secondary CPU using the shared kernel page tables.
// Called after the physical trampoline has entered the temporary high view.
void mmu_enable_secondary(void) {
    (void)arch_mmu_enable(kernel_as.asid, kernel_as.pgd_physical, kernel_mappings.pgd_physical);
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

#define MMU_PUD_SIZE (1ULL << MMU_PUD_SHIFT) // 1 GiB block
#define MMU_PMD_SIZE (1ULL << MMU_PMD_SHIFT) // 2 MiB block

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
    uint64_t pte1 = pud[pud_index(vaddr)];
    uint64_t* pmd;
    if (is_table(pte1)) {
        pmd = physical_to_kernel(pte_to_paddr(pte1));
    } else if (pte1 == 0) {
        pmd = alloc_table();
        if (!pmd) return -1;
        pud[pud_index(vaddr)] = make_table_entry(kernel_to_physical(pmd));
    } else {
        return -1;
    }
    uint64_t* entry = &pmd[pmd_index(vaddr)];
    if (*entry & PTE_VALID) return -1;
    *entry = make_block_entry(paddr, flags);
    return 0;
}

static int direct_block_is_plain_rw(uintptr_t pa, size_t block_bytes,
                                    uintptr_t image, uintptr_t physical_end,
                                    const BootMemoryMap* memory) {
    if (block_bytes == 0 || pa > UINTPTR_MAX - block_bytes) return 0;
    uintptr_t block_end = pa + block_bytes;
    // Keep the kernel image (W^X .text/.rodata + per-CPU boot stack guard
    // pages) mapped at 4 KiB granularity.
    if (pa < physical_end && block_end > image) return 0;
    for (size_t i = 0; i < memory->reserved_count; i++) {
        BootRamRange r = memory->reserved[i];
        if (pa < r.base + r.size && block_end > r.base) return 0;
    }
    return 1;
}

static void map_kernel_range(uintptr_t va, uintptr_t pa, size_t bytes, uint64_t flags) {
    extern char __cpu_stack_slots_start[], __end[];
    uintptr_t stack_slots = kernel_image_to_physical(__cpu_stack_slots_start);
    uintptr_t image_end = kernel_image_to_physical(__end);
    for (size_t offset = 0; offset < bytes; offset += MMU_PAGE_SIZE) {
        uintptr_t physical = pa + offset;
        if (physical >= stack_slots && physical < image_end
            && (physical - stack_slots) % CPU_BOOT_STACK_STRIDE < MMU_PAGE_SIZE) continue;
        if (mmu_map_page(&kernel_mappings, va + offset, pa + offset, flags) < 0)
            panic_now("kernel-mapping-allocation");
    }
}

void mmu_init(uintptr_t ram_base, size_t ram_size) {
    BootMemoryMap memory = {.banks = {{ram_base, ram_size}}, .bank_count = 1};
    mmu_init_boot_map(&memory);
}

void mmu_init_boot_map(const BootMemoryMap* memory) {
    asid_pool_init(&kernel_as);
    vm_area_pool_init();
    kernel_as.pgd = alloc_table();
    kernel_as.pgd_physical = kernel_to_physical(kernel_as.pgd);
    kernel_mappings.pgd = alloc_table();
    kernel_mappings.pgd_physical = kernel_to_physical(kernel_mappings.pgd);
    if (!kernel_as.pgd || !kernel_mappings.pgd) panic_now("kernel-root-allocation");
    vm_address_state_init(&kernel_as.vm);

    extern char __text_start[], __text_end[], __rodata_end[], __end[];
    uintptr_t text = (uintptr_t)__text_start, text_end = (uintptr_t)__text_end;
    uintptr_t ro_end = (uintptr_t)__rodata_end, end = (uintptr_t)__end;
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
    map_kernel_range(KERNEL_IMAGE_BASE, image, text - KERNEL_IMAGE_BASE, PTE_KERNEL_RO);
    map_kernel_range(text, kernel_image_to_physical(__text_start), text_end - text, PTE_KERNEL_RX);
    map_kernel_range(text_end, physical_text_end, ro_end - text_end, PTE_KERNEL_RO);
    map_kernel_range(ro_end, physical_ro_end, end - ro_end, PTE_KERNEL_RW);

    const KernelPlatform* platform = kernel_platform();
    map_kernel_range(KERNEL_MMIO_BASE + platform->uart, platform->uart, 0x1000, PTE_DEVICE);
    if (platform->rtc != 0) {
        map_kernel_range(KERNEL_MMIO_BASE + platform->rtc, platform->rtc, 0x1000, PTE_DEVICE);
    }
    map_kernel_range(KERNEL_MMIO_BASE + platform->gicd, platform->gicd, platform->gicd_size, PTE_DEVICE);
    map_kernel_range(KERNEL_MMIO_BASE + platform->gicr, platform->gicr, platform->gicr_size, PTE_DEVICE);
    const PlatformDevice* device = kernel_platform_device();
    if (device)
        map_kernel_range(KERNEL_MMIO_BASE + device->mmio_base, device->mmio_base,
                         PAGE_SIZE, PTE_DEVICE);
    if (platform->extra_mmio_size > 0)
        map_kernel_range(KERNEL_MMIO_BASE + platform->extra_mmio_base,
                         platform->extra_mmio_base, platform->extra_mmio_size,
                         PTE_DEVICE);
#if NEVA_USB_PROBE || NEVA_USB_SERVICE
    size_t usb_count;
    const UsbMmioRange* usb_ranges = kernel_usb_ranges(&usb_count);
    for (size_t i = 0; i < usb_count; i++)
        map_kernel_range(KERNEL_MMIO_BASE + usb_ranges[i].base, usb_ranges[i].base,
                         usb_ranges[i].bytes, PTE_DEVICE);
#endif
    if (vm_quota_system_init(pmm_total_count(), pmm_free_count()) != NEVA_STATUS_OK)
        panic_now("vm-system-reserve");
    mmu_enable(&kernel_as);
    LOG_INFO0("MMU: Enabled (shared high TTBR1, empty TTBR0, caches on).\n");
}

int mmu_verify_kernel_layout(void) {
    ArchMmuLayoutSnapshot snap;
    arch_mmu_read_layout(&snap);
    if (snap.lower_root_physical != kernel_as.pgd_physical
        || snap.upper_root_physical != kernel_mappings.pgd_physical
        || snap.stack_pointer < KERNEL_IMAGE_BASE || snap.vector_base < KERNEL_IMAGE_BASE
        || !snap.wxn_enabled || !table_is_empty(kernel_as.pgd)) {
        return -1;
    }
    uint8_t value;
    if (fault_access_load_u8((const uint8_t*)kernel_image_to_physical((void*)KERNEL_IMAGE_BASE), &value) != -1
        || fault_access_load_u8((const uint8_t*)kernel_platform()->uart, &value) != -1) return -1;
    extern char __text_start[], __text_end[], __cpu_stack_slots_start[];
    uintptr_t guard = (uintptr_t)__cpu_stack_slots_start + cpulocal_get()->cpu_id * CPU_BOOT_STACK_STRIDE;
    if (fault_access_load_u8((const uint8_t*)guard, &value) != -1
        || fault_access_load_u8(physical_to_kernel(kernel_image_to_physical((void*)guard)), &value) != -1)
        return -1;
    uintptr_t protected[] = {(uintptr_t)__text_start, (uintptr_t)__text_end,
        (uintptr_t)physical_to_kernel(kernel_image_to_physical(__text_start)),
        (uintptr_t)physical_to_kernel(kernel_image_to_physical(__text_end))};
    for (size_t i = 0; i < sizeof(protected) / sizeof(protected[0]); i++) {
        if (fault_access_load_u8((const uint8_t*)protected[i], &value) < 0
            || fault_access_store_u8((uint8_t*)protected[i], value) != -1) return -1;
    }
    return 0;
}
