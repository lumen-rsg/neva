//
// Physical Memory Manager Interface for Neva Microkernel
// Buddy-system allocator for physical page frames.
// Supports single-page and contiguous multi-page allocations.
//

#pragma once
#include <stdint.h>
#include <stddef.h>
#include "boot_memory.h"

#define PAGE_SIZE   4096
#define PAGE_SHIFT  12

// Maximum buddy order: 2^10 pages = 4 MB contiguous allocation
#define BUDDY_MAX_ORDER 10

// Physical-frame ownership. Every allocated frame starts with one owner
// reference. Mappings and in-flight I/O acquire additional references; pins
// prevent the last release from returning a frame to the buddy allocator.
typedef enum {
    PMM_FRAME_FREE = 0,
    PMM_FRAME_PRIVATE,
    PMM_FRAME_SHM,
    PMM_FRAME_IPC,
    PMM_FRAME_PAGE_TABLE,
    PMM_FRAME_DEVICE,
    PMM_FRAME_SLAB,
} PmmFrameKind;

// Initialize the physical memory manager.
// ram_base:    start of physical RAM (e.g., 0x40000000 for QEMU virt)
// ram_size:    total size of physical RAM in bytes
// kernel_end:  first address after kernel image + stack (from __end linker symbol)
void pmm_init(uintptr_t ram_base, size_t ram_size, uintptr_t kernel_end);

// Boot-only multi-bank initialization. All banks and metadata must be identity
// mapped RW first. Metadata must fit wholly in unreserved advertised RAM; the
// allocator reserves it automatically. Reservations exclude partial pages too.
// Metadata is packed by bank (at most 1023 padding slots between banks), not by
// physical address span. Buddy blocks never cross banks or reservations.
// Failure leaves the allocator empty. Do not reinitialize a live allocator.
size_t pmm_metadata_size(const BootMemoryMap* map);
int pmm_init_map(const BootMemoryMap* map, uintptr_t metadata, size_t metadata_bytes);
// The metadata PA is reserved; metadata_pointer is its existing writable mapping.
int pmm_init_mapped(const BootMemoryMap* map, uintptr_t metadata, void* metadata_pointer,
                    size_t metadata_bytes);

// Allocate a single physical page. Returns physical address, or 0 on failure.
uintptr_t pmm_alloc_page(void);

// Free a previously allocated physical page.
void pmm_free_page(uintptr_t paddr);

// Allocate 2^order contiguous physical pages aligned to their block size. Returns physical address, or 0 on failure.
uintptr_t pmm_alloc_pages(int order);

// Free a previously allocated contiguous block of 2^order pages.
void pmm_free_pages(uintptr_t paddr, int order);

// Acquire/release a reference to an allocated order-0 frame. The last release
// returns an unpinned frame to the allocator. All functions reject unmanaged,
// free, interior, and wrong-order addresses.
int pmm_frame_acquire(uintptr_t paddr);
int pmm_frame_release(uintptr_t paddr);
// Add/remove private fork mappings while transferring one already-reserved
// commit credit for every potentially writable shared frame.
int pmm_frame_share(uintptr_t paddr, int committed_private);
void pmm_frame_share_rollback(uintptr_t paddr, int committed_private);
int pmm_frame_mapping_release(uintptr_t paddr);

// Serialize COW resolution per shared frame without holding the PMM lock while
// copying. Claim adds a temporary frame reference and consumes one frame-owned
// commit credit. Commit materializes that credit; abort restores or releases it
// according to the remaining mapping count.
int pmm_cow_claim(uintptr_t paddr);
void pmm_cow_claim_commit(uintptr_t paddr);
void pmm_cow_claim_abort(uintptr_t paddr);
int pmm_frame_pin(uintptr_t paddr);
int pmm_frame_unpin(uintptr_t paddr);
int pmm_frame_set_kind(uintptr_t paddr, PmmFrameKind kind);
uint32_t pmm_frame_refcount(uintptr_t paddr);
uint32_t pmm_frame_pincount(uintptr_t paddr);
PmmFrameKind pmm_frame_kind(uintptr_t paddr);

// Query: number of free pages available
size_t pmm_free_count(void);

// Query: total number of managed pages
size_t pmm_total_count(void);

// Validate page states, free-list membership, counts, and buddy coalescing.
// Returns 0 when all invariants hold, or -1 on metadata corruption.
int pmm_check_invariants(void);

// Query: number of invalid, wrong-order, interior, or duplicate frees rejected.
size_t pmm_rejected_free_count(void);

// Enable SMP-safe locking in PMM. Call after MMU init completes.
void pmm_enable_smp(void);

// Establish the ordinary-user reserve after permanent PMM/MMU metadata has
// been allocated. Private lazy commitments are protected from every ordinary
// allocator until they are materialized or released.
int pmm_commit_pool_init(size_t system_reserve_pages);
int pmm_commit_reserve(size_t page_count);
void pmm_commit_release(size_t page_count);
void pmm_commit_restore(size_t page_count);
void pmm_commit_materialize(size_t page_count);
size_t pmm_commit_reserved_count(void);
size_t pmm_system_reserve_count(void);

// Allocate a page against an already-reserved private commitment. Ordinary
// user allocations may not consume the system reserve or private commitments.
uintptr_t pmm_alloc_committed_page(void);
uintptr_t pmm_alloc_user_page(void);
