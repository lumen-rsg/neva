//
// Physical Memory Manager Interface for Neva Microkernel
// Buddy-system allocator for physical page frames.
// Supports single-page and contiguous multi-page allocations.
//

#pragma once
#include <stdint.h>
#include <stddef.h>

#define PAGE_SIZE   4096
#define PAGE_SHIFT  12

// Maximum buddy order: 2^10 pages = 4 MB contiguous allocation
#define BUDDY_MAX_ORDER 10

// Initialize the physical memory manager.
// ram_base:    start of physical RAM (e.g., 0x40000000 for QEMU virt)
// ram_size:    total size of physical RAM in bytes
// kernel_end:  first address after kernel image + stack (from __end linker symbol)
void pmm_init(uintptr_t ram_base, size_t ram_size, uintptr_t kernel_end);

// Allocate a single physical page. Returns physical address, or 0 on failure.
uintptr_t pmm_alloc_page(void);

// Free a previously allocated physical page.
void pmm_free_page(uintptr_t paddr);

// Allocate 2^order contiguous physical pages. Returns physical address, or 0 on failure.
uintptr_t pmm_alloc_pages(int order);

// Free a previously allocated contiguous block of 2^order pages.
void pmm_free_pages(uintptr_t paddr, int order);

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
