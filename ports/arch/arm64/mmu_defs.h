#pragma once
#include <stdint.h>

// ============================================================================
// Page Table Constants (ARM64 4-level 48-bit VA, 4 KB granule)
// ============================================================================

#define MMU_PAGE_SHIFT      12
#define MMU_PAGE_SIZE       (1ULL << MMU_PAGE_SHIFT)   // 4096

#define MMU_PTE_PER_TABLE   512
#define MMU_TABLE_SIZE      (MMU_PTE_PER_TABLE * sizeof(uint64_t)) // 4096

// Virtual address split (48-bit VA, 4 levels x 9 bits + 12 offset)
#define MMU_VA_BITS         48
#define MMU_PGD_SHIFT       39
#define MMU_PUD_SHIFT       30
#define MMU_PMD_SHIFT       21
#define MMU_PTE_SHIFT       12

// Canonical address boundaries
#define MMU_USER_VA_TOP     0x0000FFFFFFFFFFFFULL
#define MMU_KERNEL_VA_BASE  0xFFFF000000000000ULL

// ============================================================================
// PTE Flags
// ============================================================================

// Bit positions in ARM64 PTE (block/page descriptor)
#define PTE_VALID       (1ULL << 0)   // Entry is valid
#define PTE_TABLE       (1ULL << 1)   // Entry is a table (not a block)
#define PTE_AF          (1ULL << 10)  // Access Flag (must be set)
#define PTE_NG          (1ULL << 11)  // Non-Global (TLB tagged by ASID)
#define PTE_PXN         (1ULL << 53)  // Privileged Execute Never
#define PTE_UXN         (1ULL << 54)  // Unprivileged Execute Never

// Software-defined bits [57:55] record who owns an EL0 mapping's physical
// frame. ARM64 ignores these bits during translation. Teardown releases only
// PRIVATE frames; SHM objects, IPC senders, and devices retain ownership of
// their externally backed frames.
#define PTE_BACKING_SHIFT    55U
#define PTE_BACKING_MASK     (7ULL << PTE_BACKING_SHIFT)
#define PTE_BACKING_PRIVATE  (1ULL << PTE_BACKING_SHIFT)
#define PTE_BACKING_SHM      (2ULL << PTE_BACKING_SHIFT)
#define PTE_BACKING_IPC      (3ULL << PTE_BACKING_SHIFT)
#define PTE_BACKING_DEVICE   (4ULL << PTE_BACKING_SHIFT)
#define PTE_BACKING_VM_OBJECT (5ULL << PTE_BACKING_SHIFT)
#define PTE_SW_COW            (1ULL << 58)
#define PTE_SOFTWARE_MASK     (PTE_BACKING_MASK | PTE_SW_COW)

// Shareability attributes (bits [9:8])
#define PTE_INNER_SH    (3ULL << 8)   // Inner Shareable
#define PTE_OUTER_SH    (2ULL << 8)   // Outer Shareable

// Access permissions
#define PTE_RO          (1ULL << 7)   // AP[2]: Read-Only
#define PTE_USER        (1ULL << 6)   // AP[1]: Accessible from EL0

// MAIR attribute indices — must match MAIR_EL1 programming in mmu_hw.c:
//   MAIR attr[0] = 0x00 (Device-nGnRnE)
//   MAIR attr[1] = 0xFF (Normal Write-Back Cacheable)
//   MAIR attr[2] = 0x44 (Normal Non-Cacheable)
// PTE bits [4:2] = AttrIndx[2:0]
#define PTE_ATTR_DEVICE     (0ULL << 2)  // MAIR index 0: Device-nGnRnE
#define PTE_ATTR_NORMAL     (1ULL << 2)  // MAIR index 1: Normal WB Cacheable
#define PTE_ATTR_NORMAL_NC  (2ULL << 2)  // MAIR index 2: Normal Non-Cacheable

// Convenience flag combinations
#define PTE_KERNEL_EXEC     (PTE_VALID | PTE_AF | PTE_INNER_SH | PTE_ATTR_NORMAL)
#define PTE_KERNEL_RW       (PTE_VALID | PTE_AF | PTE_INNER_SH | PTE_ATTR_NORMAL | PTE_PXN | PTE_UXN)
#define PTE_KERNEL_RX       (PTE_VALID | PTE_AF | PTE_RO | PTE_INNER_SH | PTE_ATTR_NORMAL | PTE_UXN)
#define PTE_KERNEL_RO       (PTE_VALID | PTE_AF | PTE_RO | PTE_INNER_SH | PTE_ATTR_NORMAL | PTE_PXN | PTE_UXN)
#define PTE_DEVICE          (PTE_VALID | PTE_AF | PTE_INNER_SH | PTE_ATTR_DEVICE | PTE_PXN | PTE_UXN)
#define PTE_USER_RW \
    (PTE_VALID | PTE_AF | PTE_NG | PTE_USER | PTE_INNER_SH | PTE_ATTR_NORMAL \
     | PTE_PXN | PTE_UXN)
#define PTE_USER_RO \
    (PTE_VALID | PTE_AF | PTE_NG | PTE_USER | PTE_RO | PTE_INNER_SH \
     | PTE_ATTR_NORMAL | PTE_PXN | PTE_UXN)
#define PTE_USER_RX \
    (PTE_VALID | PTE_AF | PTE_NG | PTE_USER | PTE_RO | PTE_INNER_SH \
     | PTE_ATTR_NORMAL | PTE_PXN)
// PTE_USER_EXEC maps RWX — do not use for code pages. Use PTE_USER_RX instead.
#define PTE_USER_EXEC       (PTE_VALID | PTE_AF | PTE_NG | PTE_USER | PTE_INNER_SH | PTE_ATTR_NORMAL)

// User mapping kinds. Callers allocating a private PMM frame transfer its
// ownership to the address space with PRIVATE. External owners use the
// corresponding non-owning backing type.
#define PTE_USER_PRIVATE_RW (PTE_USER_RW | PTE_BACKING_PRIVATE)
#define PTE_USER_PRIVATE_RO (PTE_USER_RO | PTE_BACKING_PRIVATE)
#define PTE_USER_PRIVATE_RX (PTE_USER_RX | PTE_BACKING_PRIVATE)
#define PTE_USER_SHM_RW     (PTE_USER_RW | PTE_BACKING_SHM)
#define PTE_USER_SHM_RO     (PTE_USER_RO | PTE_BACKING_SHM)
#define PTE_USER_IPC_RW     (PTE_USER_RW | PTE_BACKING_IPC)
#define PTE_USER_DEVICE_RW  (PTE_USER_RW | PTE_BACKING_DEVICE)
#define PTE_USER_VM_OBJECT_RW (PTE_USER_RW | PTE_BACKING_VM_OBJECT)
#define PTE_USER_VM_OBJECT_RO (PTE_USER_RO | PTE_BACKING_VM_OBJECT)
#define PTE_USER_VM_OBJECT_RX (PTE_USER_RX | PTE_BACKING_VM_OBJECT)

#define PTE_OUTPUT_ADDRESS_MASK 0x0000FFFFFFFFF000ULL
#define PTE_HARDWARE_LEAF_MASK (PTE_VALID | PTE_AF | PTE_NG | PTE_PXN | PTE_UXN | \
                                PTE_INNER_SH | PTE_OUTER_SH | PTE_RO | PTE_USER | \
                                (7ULL << 2))

_Static_assert((PTE_SOFTWARE_MASK & PTE_OUTPUT_ADDRESS_MASK) == 0,
               "PTE software bits overlap the output address");
_Static_assert((PTE_SOFTWARE_MASK & PTE_HARDWARE_LEAF_MASK) == 0,
               "PTE software bits overlap hardware leaf attributes");
_Static_assert((PTE_USER_PRIVATE_RW & PTE_NG) != 0
               && (PTE_USER_PRIVATE_RO & PTE_NG) != 0
               && (PTE_USER_PRIVATE_RX & PTE_NG) != 0,
               "all EL0 PTE templates must be non-global");
