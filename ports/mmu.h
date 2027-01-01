//
// MMU Interface for Neva Microkernel
//

#pragma once
#include <stdint.h>
#include <stddef.h>
#include "neva_abi.h"
#include "vm.h"
#include "boot_memory.h"
#include "arch/mmu_defs.h"

// ============================================================================
// Address Space
// ============================================================================

typedef struct AddressSpace {
    uint64_t* pgd;          // Root page table (PGD) — 512 entries
    uintptr_t pgd_physical; // Physical root supplied to TTBR; pgd is a kernel pointer.
    uint64_t  asid;         // Lifetime-owned TLB tag; zero only for kernel/retired spaces
    uint64_t  asid_generation; // ASID rollover epoch (0 = unallocated/deferred)
    uint64_t  asid_cookie;  // Atomic packed (generation << 16) | tag for lock-free fast paths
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

// Map a physical MMIO range into the shared kernel MMIO window (TTBR1).
int mmu_map_kernel_mmio(uintptr_t physical_base, size_t byte_length);

// Map a single page: virtual → physical with given flags. EL0 callers must
// publish a covering typed VMA and hold either its VM lock or exclusive
// ownership of an unpublished address space.
int mmu_map_page(AddressSpace* as, uintptr_t vaddr, uintptr_t paddr, uint64_t flags);

// Make one physical page written through the RAM direct map visible
// to subsequent instruction fetches before an executable leaf is published.
void mmu_sync_instruction_page(uintptr_t paddr);

// Remap a single page under the same VM-lock/VMA precondition.
int mmu_remap_page(AddressSpace* as, uintptr_t vaddr, uint64_t flags);

// Remap private resident leaves across [start, end) with batched TLB maintenance.
void mmu_remap_private_range(AddressSpace* as, uintptr_t start,
                             uintptr_t end, VmProt prot);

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
int mmu_promote_vm_object_cow(AddressSpace* as, uintptr_t vaddr,
                              uintptr_t expected_vmo_paddr,
                              uintptr_t replacement_paddr,
                              uint64_t new_flags);

// Unmap a single page and release its mapping-held ownership reference. Typed
// callers update the covering VMA in the same VM-lock transaction. Returns the
// physical address that was mapped, or 0 when no mapping existed.
uintptr_t mmu_unmap_page(AddressSpace* as, uintptr_t vaddr);

// Unmap all present user mappings in [start, end) with batched TLB invalidation.
void mmu_unmap_range(AddressSpace* as, uintptr_t start, uintptr_t end);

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

#if !defined(NEVA_HOST_TEST)
// VMO-only range unmap and lookup preserve private COW pages inside MAP_PRIVATE
// VMO areas on all architectures (both 48-bit ARM64 and 31-bit MIPS32).
void mmu_unmap_vmo_only_range(AddressSpace* as, uintptr_t start, uintptr_t end);
uintptr_t mmu_get_vmo_physical(AddressSpace* as, uintptr_t vaddr);
#else
static inline void mmu_unmap_vmo_only_range(AddressSpace* as, uintptr_t start,
                                            uintptr_t end) {
    mmu_unmap_range(as, start, end);
}
static inline uintptr_t mmu_get_vmo_physical(AddressSpace* as,
                                             uintptr_t vaddr) {
    return mmu_get_physical(as, vaddr);
}
#endif

#if !defined(NEVA_HOST_TEST) && (MMU_VA_BITS == 48)
// Single-walk fast-path helpers for 4-level page tables (caller holds as->vm.lock).
uint64_t* mmu_walk_user_pte(AddressSpace* as, uintptr_t vaddr, int alloc);
int mmu_map_page_area_pte(AddressSpace* as, const VmArea* area, uintptr_t vaddr,
                          uint64_t* pte, uintptr_t paddr, uint64_t flags);
int mmu_resolve_cow_pte(AddressSpace* as, const VmArea* area, uintptr_t vaddr,
                        uint64_t* pte, uintptr_t expected_paddr,
                        uintptr_t replacement_paddr);
int mmu_promote_vm_object_cow_pte(AddressSpace* as, const VmArea* area,
                                  uintptr_t vaddr, uint64_t* pte,
                                  uintptr_t expected_vmo_paddr,
                                  uintptr_t replacement_paddr,
                                  uint64_t new_flags);
int mmu_map_pages_batch(AddressSpace* as, const VmArea* area, uintptr_t vaddr,
                        const uintptr_t* paddrs, size_t count, uint64_t flags);
int mmu_map_user_block_2m(AddressSpace* as, uintptr_t vaddr, uintptr_t paddr,
                          uint64_t flags);
int mmu_prepare_split_range(AddressSpace* as, uintptr_t start, uintptr_t end);
int mmu_count_private_pages_range(AddressSpace* as, uintptr_t start,
                                  uintptr_t end, size_t* count_out);
void mmu_hide_private_range(AddressSpace* as, uintptr_t start, uintptr_t end,
                            VmRetainedReservation* retained);
void mmu_restore_private_range(AddressSpace* as, uintptr_t start, uintptr_t end,
                               VmProt prot);
#else
static inline int mmu_map_pages_batch(AddressSpace* as, const VmArea* area,
                                      uintptr_t vaddr, const uintptr_t* paddrs,
                                      size_t count, uint64_t flags) {
    (void)area;
    for (size_t i = 0; i < count; i++) {
        if (mmu_map_page(as, vaddr + i * MMU_PAGE_SIZE, paddrs[i], flags) < 0) {
            while (i > 0) {
                i--;
                (void)mmu_unmap_page(as, vaddr + i * MMU_PAGE_SIZE);
            }
            return -1;
        }
    }
    return 0;
}
static inline int mmu_map_user_block_2m(AddressSpace* as, uintptr_t vaddr,
                                        uintptr_t paddr, uint64_t flags) {
    (void)as; (void)vaddr; (void)paddr; (void)flags;
    return -1;
}
static inline int mmu_prepare_split_range(AddressSpace* as, uintptr_t start,
                                          uintptr_t end) {
    (void)as; (void)start; (void)end;
    return 0;
}
#endif

// Translate an EL0-accessible virtual address. The returned physical address
// includes the page offset. If write_access is non-zero, read-only mappings are
// rejected. Returns 0 on success, -1 for an invalid or inaccessible mapping.
int mmu_translate_user(AddressSpace* as, uintptr_t vaddr, int write_access,
                       uintptr_t* out_paddr);

// Translate an EL0 RAM mapping while holding as->vm.lock, reject device or
// unwritable mappings, and pin the underlying physical page via pmm_frame_pin.
// Returns 0 on success (caller must call pmm_frame_unpin on the page base),
// -2 if the mapping is a device/non-RAM backing, or -1 otherwise.
int mmu_translate_and_pin_user_ram(AddressSpace* as, uintptr_t vaddr,
                                   int write_access, uintptr_t* out_paddr);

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
               && (USER_ET_DYN_BASE % USER_PAGE_SIZE) == 0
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
_Static_assert(USER_CODE_BASE <= USER_ET_DYN_BASE
               && USER_ET_DYN_BASE < USER_IMAGE_LIMIT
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
#if defined(UINTPTR_MAX) && UINTPTR_MAX == 0xFFFFFFFFUL
_Static_assert(USER_STACK_TOP == 0x7FFFF000ULL,
               "32-bit user stack must end below 2 GiB KUSEG");
#else
_Static_assert(USER_STACK_TOP == 0x0000008000000000ULL,
               "user stack must end at the 512 GiB user VA boundary");
#endif
_Static_assert(USER_STARTUP_INFO_BASE
                   == USER_TRAMPOLINE_BASE + USER_PAGE_SIZE,
               "startup page must follow the exit trampoline");

// Boot/secondary gate: empty TTBR0, high execution context, aliases and guards.
int mmu_verify_kernel_layout(void);
