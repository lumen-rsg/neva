//
// ARM64 MMU Interface for Neva Microkernel
// 4-level page table management for 48-bit virtual addresses.
// Uses 4 KB granule: PGD → PUD → PMD → PTE.
//

#pragma once
#include <stdint.h>
#include <stddef.h>
#include "neva_abi.h"
#include "vm.h"
#include "boot_memory.h"

// ============================================================================
// Page Table Constants
// ============================================================================

#define MMU_PAGE_SHIFT      12
#define MMU_PAGE_SIZE       (1ULL << MMU_PAGE_SHIFT)   // 4096

#define MMU_PTE_PER_TABLE   512
#define MMU_TABLE_SIZE      (MMU_PTE_PER_TABLE * sizeof(uint64_t)) // 4096

// Virtual address split (48-bit VA, 4 levels × 9 bits + 12 offset)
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

// MAIR attribute indices — must match MAIR_EL1 programming in mmu.c:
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

// ============================================================================
// Address Space
// ============================================================================

typedef struct AddressSpace {
    uint64_t* pgd;          // Root page table (PGD) — 512 entries
    uintptr_t pgd_physical; // Physical root supplied to TTBR; pgd is a kernel pointer.
    uint64_t  asid;         // Lifetime-owned TLB tag; zero only for kernel/retired spaces
    uintptr_t user_base;    // Start of user-mapped region
    size_t    user_size;    // Size of user-mapped region
    VmAddressState vm;        // Bounded VMA map, lock, and lifetime pin
} AddressSpace;

// ============================================================================
// MMU API
// ============================================================================

// Initialize shared high kernel mappings and an empty idle TTBR0.
// ram_base/ram_size: the physical RAM range admitted to the direct map.
void mmu_init(uintptr_t ram_base, size_t ram_size);
void mmu_init_boot_map(const BootMemoryMap* memory);

// Create a new empty address space with a PGD and a lifetime-owned 8-bit ASID.
// NULL also reports exhaustion of the 255 user tags; live tags are never stolen.
AddressSpace* mmu_create_address_space(void);

// Close an address space to new pins, destroy all user mappings and page tables,
// and release its VMA state/tag. Callers must first detach the space from every
// CPU and exclude future activation. BUSY preserves the closed space and tag
// while VM pins or an installed TTBR0 reference remain.
NevaStatus mmu_destroy_address_space(AddressSpace* as);

// Clear all EL0 mappings, release private frames, and free unshared page tables.
void mmu_destroy_user_mapping(AddressSpace* as);

// Clone inheritable user mappings with copy-on-write private pages. The child
// starts with an empty private TTBR0. Preparation failure leaves parent leaf
// descriptors unchanged and returns -1.
int mmu_fork_user_mapping(AddressSpace* child, AddressSpace* parent);

// Map a single page: virtual → physical with given flags. EL0 callers must
// publish a covering typed VMA and hold either its VM lock or exclusive
// ownership of an unpublished address space.
int mmu_map_page(AddressSpace* as, uintptr_t vaddr, uintptr_t paddr, uint64_t flags);

// Make one physical page written through the RAM direct map visible
// to subsequent instruction fetches before an executable leaf is published.
void mmu_sync_instruction_page(uintptr_t paddr);

// Remap a single page under the same VM-lock/VMA precondition.
int mmu_remap_page(AddressSpace* as, uintptr_t vaddr, uint64_t flags);

// Derive private leaf permissions from VMA protection and the frame's current
// sharing state. A writable mapping stays read-only+COW while another frame
// reference exists.
uint64_t mmu_private_page_flags(uintptr_t paddr, VmProt prot);

// Inspect and resolve a private COW leaf while the address-space VM lock is
// held. A zero replacement restores write access to a sole-owned frame; a
// nonzero replacement transfers that new frame into the mapping and releases
// the mapping reference to the expected old frame.
int mmu_get_cow_page(AddressSpace* as, uintptr_t vaddr,
                     uintptr_t* out_paddr);
int mmu_resolve_cow_page(AddressSpace* as, uintptr_t vaddr,
                         uintptr_t expected_paddr,
                         uintptr_t replacement_paddr);

// Unmap a single page and release its mapping-held ownership reference. Typed
// callers update the covering VMA in the same VM-lock transaction. Returns the
// physical address that was mapped, or 0 when no mapping existed.
uintptr_t mmu_unmap_page(AddressSpace* as, uintptr_t vaddr);

// Preallocates every page-table level needed by a user range without
// publishing leaf descriptors. Rollback callers prune empty levels.
int mmu_prepare_user_tables(AddressSpace* as, uintptr_t start, uintptr_t end);

// Transfers one private mapping between a valid user PTE and retained VM side
// metadata. Neither operation changes the frame's owner reference.
uintptr_t mmu_hide_private_page(AddressSpace* as, uintptr_t vaddr);
int mmu_restore_private_page(AddressSpace* as, uintptr_t vaddr,
                             uintptr_t paddr, uint64_t flags);

// Releases empty private page-table levels left by a rolled-back or removed
// user range. The caller holds the address-space VM lock.
void mmu_prune_empty_user_tables(AddressSpace* as, uintptr_t start,
                                 uintptr_t end);

// Get the physical address mapped at a virtual address (0 if not mapped)
uintptr_t mmu_get_physical(AddressSpace* as, uintptr_t vaddr);

// Translate an EL0-accessible virtual address. The returned physical address
// includes the page offset. If write_access is non-zero, read-only mappings are
// rejected. Returns 0 on success, -1 for an invalid or inaccessible mapping.
int mmu_translate_user(AddressSpace* as, uintptr_t vaddr, int write_access,
                       uintptr_t* out_paddr);

// Return 1 only when vaddr resolves to an EL0-accessible executable page.
int mmu_user_executable(AddressSpace* as, uintptr_t vaddr);

// Return only non-address leaf state for diagnostics and invariant tests.
uint64_t mmu_user_page_state(AddressSpace* as, uintptr_t vaddr);

// Map a range of pages (convenience wrapper)
int mmu_map_range(AddressSpace* as, uintptr_t vaddr, uintptr_t paddr,
                  size_t num_pages, uint64_t flags);

// Identity-map a range (vaddr == paddr)
int mmu_identity_map(AddressSpace* as, uintptr_t start, uintptr_t end, uint64_t flags);

// ============================================================================
// TLB Maintenance
// ============================================================================

void mmu_tlb_invalidate_all(void);
void mmu_tlb_invalidate_page(AddressSpace* as, uintptr_t vaddr);
void mmu_tlb_invalidate_address_space(AddressSpace* as);

// ============================================================================
// Hardware Control
// ============================================================================

// Enable the MMU using the given address space's PGD
void mmu_enable(AddressSpace* as);

// Enable MMU on a secondary CPU using the shared kernel page tables
void mmu_enable_secondary(void);

// Get the empty idle TTBR0 address space (the high TTBR1 is separate).
AddressSpace* mmu_kernel_address_space(void);

// Activate an address space on the current CPU with the required barriers.
void mmu_activate_address_space(AddressSpace* as);

// ============================================================================
// User Process Memory Layout
// ============================================================================

_Static_assert(USER_PAGE_SIZE == MMU_PAGE_SIZE, "public and MMU page sizes differ");
_Static_assert((USER_CODE_BASE % USER_PAGE_SIZE) == 0
               && (USER_IMAGE_LIMIT % USER_PAGE_SIZE) == 0
               && (USER_SHM_BASE % USER_PAGE_SIZE) == 0
               && (USER_SHM_TOP % USER_PAGE_SIZE) == 0
               && (USER_IPCBUF_BASE % USER_PAGE_SIZE) == 0
               && (USER_SIGTRAMP_BASE % USER_PAGE_SIZE) == 0
               && (USER_ARGV_BASE % USER_PAGE_SIZE) == 0
               && (USER_EXEC_INFO_BASE % USER_PAGE_SIZE) == 0
               && (USER_TRAMPOLINE_BASE % USER_PAGE_SIZE) == 0
               && (USER_STARTUP_INFO_BASE % USER_PAGE_SIZE) == 0
               && (USER_MMAP_BASE % USER_PAGE_SIZE) == 0
               && (USER_MMAP_TOP % USER_PAGE_SIZE) == 0
               && (USER_STACK_GUARD_BASE % USER_PAGE_SIZE) == 0
               && (USER_STACK_BASE % USER_PAGE_SIZE) == 0
               && (USER_STACK_TOP % USER_PAGE_SIZE) == 0,
               "Item C user layout must be page aligned");
_Static_assert(USER_CODE_BASE < USER_IMAGE_LIMIT
               && USER_IMAGE_LIMIT < USER_SHM_BASE
               && USER_SHM_BASE < USER_SHM_TOP
               && USER_SHM_TOP == USER_IPCBUF_BASE
               && USER_IPCBUF_BASE < USER_SIGTRAMP_BASE
               && USER_SIGTRAMP_BASE < USER_ARGV_BASE
               && USER_ARGV_BASE < USER_EXEC_INFO_BASE
               && USER_EXEC_INFO_BASE < USER_TRAMPOLINE_BASE
               && USER_TRAMPOLINE_BASE < USER_STARTUP_INFO_BASE
               && USER_STARTUP_INFO_BASE < USER_MMAP_BASE
               && USER_MMAP_BASE < USER_MMAP_TOP
               && USER_MMAP_TOP < USER_STACK_GUARD_BASE
               && USER_STACK_GUARD_BASE < USER_STACK_BASE
               && USER_STACK_BASE < USER_STACK_TOP
               && USER_STACK_TOP <= MMU_USER_VA_TOP,
               "Item C user layout ordering changed");
_Static_assert(USER_STACK_BASE - USER_STACK_GUARD_BASE == USER_PAGE_SIZE,
               "stack guard must be one page");
_Static_assert(USER_STACK_TOP - USER_STACK_BASE == 16 * USER_PAGE_SIZE,
               "user stack must be 64 KiB");
_Static_assert(USER_STACK_TOP == 0x40000000ULL,
               "user stack must end below the QEMU RAM aperture");
_Static_assert(USER_STARTUP_INFO_BASE
                   == USER_TRAMPOLINE_BASE + USER_PAGE_SIZE,
               "startup page must follow the exit trampoline");

// Boot/secondary gate: empty TTBR0, high execution context, aliases and guards.
int mmu_verify_kernel_layout(void);
