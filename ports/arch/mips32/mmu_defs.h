#pragma once
#include <stdint.h>

// ============================================================================
// Page Table Constants (MIPS32 2-level KUSEG software page table, 4 KB pages)
// ============================================================================

#define MMU_PAGE_SHIFT      12
#define MMU_PAGE_SIZE       (1UL << MMU_PAGE_SHIFT)

#define MMU_PTE_PER_TABLE   512
#define MMU_TABLE_SIZE      (MMU_PTE_PER_TABLE * sizeof(uint64_t))

// Virtual address split (31-bit KUSEG VA: 10-bit PGD + 9-bit PT + 12-bit offset)
#define MMU_VA_BITS         31
#define MMU_PGD_SHIFT       21
#define MMU_PMD_SHIFT       MMU_PGD_SHIFT
#define MMU_PTE_SHIFT       12

#define MMU_USER_VA_TOP     0x7FFFFFFFUL
#define MMU_KERNEL_VA_BASE  0x80000000UL

// ============================================================================
// MIPS32 Hardware JTLB EntryLo0/EntryLo1 Bits
// ============================================================================

#define MIPS_TLB_GLOBAL       (1U << 0)
#define MIPS_TLB_VALID        (1U << 1)
#define MIPS_TLB_DIRTY        (1U << 2)
#define MIPS_TLB_CCA_UNCACHED (2U << 3)
#define MIPS_TLB_CCA_CACHED_WB (3U << 3)
#define MIPS_TLB_PFN_SHIFT    6

// ============================================================================
// Software 64-bit PTE Flags (compatible with ports/mmu.h)
// ============================================================================

#define PTE_VALID           (1ULL << 0)
#define PTE_USER            (1ULL << 1)
#define PTE_RO              (1ULL << 2)
#define PTE_NG              (1ULL << 3)
#define PTE_PXN             (1ULL << 4)
#define PTE_UXN             (1ULL << 5)
#define PTE_ATTR_NORMAL     (0ULL << 6)
#define PTE_ATTR_DEVICE     (1ULL << 6)
#define PTE_ATTR_NORMAL_NC  PTE_ATTR_DEVICE
#define PTE_AF              0ULL
#define PTE_INNER_SH        0ULL
#define PTE_COW             (1ULL << 55)

#define PTE_BACKING_SHIFT     56
#define PTE_BACKING_MASK      (7ULL << PTE_BACKING_SHIFT)
#define PTE_BACKING_PRIVATE   (1ULL << PTE_BACKING_SHIFT)
#define PTE_BACKING_SHM       (2ULL << PTE_BACKING_SHIFT)
#define PTE_BACKING_IPC       (3ULL << PTE_BACKING_SHIFT)
#define PTE_BACKING_DEVICE    (4ULL << PTE_BACKING_SHIFT)
#define PTE_BACKING_VM_OBJECT (5ULL << PTE_BACKING_SHIFT)

#define PTE_USER_RW (PTE_VALID | PTE_NG | PTE_USER | PTE_ATTR_NORMAL | PTE_PXN | PTE_UXN)
#define PTE_USER_RO (PTE_VALID | PTE_NG | PTE_USER | PTE_RO | PTE_ATTR_NORMAL | PTE_PXN | PTE_UXN)
#define PTE_USER_RX (PTE_VALID | PTE_NG | PTE_USER | PTE_RO | PTE_ATTR_NORMAL | PTE_PXN)
#define PTE_DEVICE  (PTE_VALID | PTE_ATTR_DEVICE | PTE_PXN | PTE_UXN)

#define PTE_USER_PRIVATE_RW   (PTE_USER_RW | PTE_BACKING_PRIVATE)
#define PTE_USER_PRIVATE_RO   (PTE_USER_RO | PTE_BACKING_PRIVATE)
#define PTE_USER_PRIVATE_RX   (PTE_USER_RX | PTE_BACKING_PRIVATE)
#define PTE_USER_SHM_RW       (PTE_USER_RW | PTE_BACKING_SHM)
#define PTE_USER_SHM_RO       (PTE_USER_RO | PTE_BACKING_SHM)
#define PTE_USER_IPC_RW       (PTE_USER_RW | PTE_BACKING_IPC)
#define PTE_USER_DEVICE_RW    (PTE_USER_RW | PTE_ATTR_DEVICE | PTE_BACKING_DEVICE)
#define PTE_USER_VM_OBJECT_RW (PTE_USER_RW | PTE_BACKING_VM_OBJECT)
#define PTE_USER_VM_OBJECT_RO (PTE_USER_RO | PTE_BACKING_VM_OBJECT)
#define PTE_USER_VM_OBJECT_RX (PTE_USER_RX | PTE_BACKING_VM_OBJECT)

#define PTE_OUTPUT_ADDRESS_MASK 0x00000000FFFFF000ULL
#define PTE_SOFTWARE_MASK       (PTE_COW | PTE_BACKING_MASK)
#define PTE_HARDWARE_LEAF_MASK  (PTE_VALID | PTE_USER | PTE_RO | PTE_NG | PTE_PXN | PTE_UXN | PTE_ATTR_DEVICE)

_Static_assert((PTE_SOFTWARE_MASK & PTE_OUTPUT_ADDRESS_MASK) == 0,
               "PTE software bits overlap the output address");
_Static_assert((PTE_HARDWARE_LEAF_MASK & PTE_OUTPUT_ADDRESS_MASK) == 0,
               "PTE hardware bits overlap the output address");
_Static_assert((PTE_SOFTWARE_MASK & PTE_HARDWARE_LEAF_MASK) == 0,
               "PTE software bits overlap hardware leaf attributes");
_Static_assert((PTE_USER_PRIVATE_RW & PTE_NG) != 0
               && (PTE_USER_PRIVATE_RO & PTE_NG) != 0
               && (PTE_USER_PRIVATE_RX & PTE_NG) != 0,
               "all EL0 PTE templates must be non-global");
