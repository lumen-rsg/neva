//
// Buddy-system physical page frame allocator.
// Manages all physical RAM, supporting single-page and contiguous multi-page
// allocations. Orders 0..10 allow up to 2^10 = 1024 pages (4 MB) contiguous.
//
// Free list nodes are embedded in the free pages themselves (BuddyNode).
// A buddy bitmap enables O(1) merge detection on free.
//

#include "pmm.h"
#include "debug.h"
#include "spinlock.h"
#include <stdint.h>
#include <stddef.h>

#define BUDDY_NR_ORDERS  (BUDDY_MAX_ORDER + 1)
#define ORDER_INVALID    0xFF

// Embedded free list node — stored at offset 0 of a free page
typedef struct BuddyNode {
    struct BuddyNode* next;
} BuddyNode;

// Per-order free list heads
static BuddyNode* free_lists[BUDDY_NR_ORDERS];

// Per-page order tracking: order of block starting at this page index,
// or ORDER_INVALID for interior pages of a larger block.
static uint8_t* page_order_map;

// Flat buddy bitmap for O(1) merge detection.
// For order k, bit at position (page_idx >> (k+1)) toggles on alloc/free.
// If bit=0 after toggle, buddy is also free -> merge.
static uint32_t* buddy_map;

// Precomputed bit offsets into buddy_map for each order
static size_t buddy_map_offsets[BUDDY_NR_ORDERS];
static size_t buddy_map_total_words;

// Managed range
static uintptr_t pmm_base = 0;
static uintptr_t pmm_top = 0;
static size_t total_pages = 0;
static size_t free_pages = 0;

// SMP-safe locking
static SpinLock g_pmm_lock;
static int pmm_smp_ready = 0;

void pmm_enable_smp(void) {
    pmm_smp_ready = 1;
}

// ============================================================================
// Helpers
// ============================================================================

static inline size_t paddr_to_idx(uintptr_t paddr) {
    return (paddr - pmm_base) / PAGE_SIZE;
}

static inline uintptr_t idx_to_paddr(size_t idx) {
    return pmm_base + idx * PAGE_SIZE;
}

static inline size_t block_size(int order) {
    return (size_t)1 << order;
}

// ============================================================================
// Buddy bitmap operations
// ============================================================================

static inline void buddy_bit_toggle(size_t block_idx, int order) {
    size_t bit_pos = buddy_map_offsets[order] + (block_idx >> (order + 1));
    buddy_map[bit_pos / 32] ^= (1U << (bit_pos % 32));
}

static inline int buddy_bit_test(size_t block_idx, int order) {
    size_t bit_pos = buddy_map_offsets[order] + (block_idx >> (order + 1));
    return (buddy_map[bit_pos / 32] >> (bit_pos % 32)) & 1;
}

// ============================================================================
// Free list operations
// ============================================================================

static inline void free_list_push(int order, size_t idx) {
    BuddyNode* node = (BuddyNode*)idx_to_paddr(idx);
    node->next = free_lists[order];
    free_lists[order] = node;
}

static inline size_t free_list_pop(int order) {
    BuddyNode* node = free_lists[order];
    if (!node) return (size_t)-1;
    free_lists[order] = node->next;
    return paddr_to_idx((uintptr_t)node);
}

// Remove a specific node from a free list (needed for buddy merge)
static void free_list_remove(int order, size_t target_idx) {
    BuddyNode* target = (BuddyNode*)idx_to_paddr(target_idx);
    BuddyNode** pp = &free_lists[order];
    while (*pp) {
        if (*pp == target) {
            *pp = target->next;
            return;
        }
        pp = &(*pp)->next;
    }
}

// ============================================================================
// Core allocation
// ============================================================================

static uintptr_t buddy_alloc(int order) {
    int need_lock = pmm_smp_ready;
    uint64_t flags = 0;
    if (need_lock) flags = spinlock_acquire_irqsave(&g_pmm_lock);

    // Find first available order >= requested
    int avail = order;
    while (avail < BUDDY_NR_ORDERS && free_lists[avail] == NULL) {
        avail++;
    }
    if (avail >= BUDDY_NR_ORDERS) {
        if (need_lock) { spinlock_release(&g_pmm_lock); spinlock_irq_restore(flags); }
        return 0;
    }

    // Pop the oversized block and toggle buddy bit to mark as allocated.
    size_t block = free_list_pop(avail);
    buddy_bit_toggle(block, avail);

    // Split down to requested order: keep one half as the working block,
    // push the buddy half to the lower-order free list.  Toggle the buddy
    // bit for each push so the bitmap stays in sync across all orders.
    while (avail > order) {
        avail--;
        size_t buddy = block ^ block_size(avail);
        page_order_map[buddy] = (uint8_t)avail;
        free_list_push(avail, buddy);
        buddy_bit_toggle(buddy, avail);
        page_order_map[block] = (uint8_t)avail;
    }

    // Mark all pages in the block
    page_order_map[block] = (uint8_t)order;
    for (size_t i = 1; i < block_size(order); i++) {
        page_order_map[block + i] = ORDER_INVALID;
    }

    free_pages -= block_size(order);

    if (need_lock) { spinlock_release(&g_pmm_lock); spinlock_irq_restore(flags); }
    return idx_to_paddr(block);
}

static void buddy_free_block(size_t idx, int order) {
    // Attempt to coalesce with buddy
    while (order < BUDDY_MAX_ORDER) {
        size_t buddy = idx ^ block_size(order);

        // Check buddy is in range and same order
        if (buddy >= total_pages) break;
        if (page_order_map[buddy] != (uint8_t)order) break;

        // Check buddy bit: if 1 after toggling, buddy is allocated
        buddy_bit_toggle(idx, order);
        if (buddy_bit_test(idx, order)) {
            // Buddy is allocated — cannot merge
            buddy_bit_toggle(idx, order);  // toggle back
            break;
        }

        // Buddy is free — merge
        free_list_remove(order, buddy);
        page_order_map[buddy] = ORDER_INVALID;

        // Move to parent block
        idx = idx & ~block_size(order);  // lower of the pair
        order++;
    }

    // Place merged block
    page_order_map[idx] = (uint8_t)order;
    free_list_push(order, idx);
    buddy_bit_toggle(idx, order);
}

static void buddy_free_internal(uintptr_t paddr, int order) {
    int need_lock = pmm_smp_ready;
    uint64_t flags = 0;
    if (need_lock) flags = spinlock_acquire_irqsave(&g_pmm_lock);

    size_t idx = paddr_to_idx(paddr);

    // Clear page_order_map for all pages in block
    page_order_map[idx] = ORDER_INVALID;
    for (size_t i = 1; i < block_size(order); i++) {
        page_order_map[idx + i] = ORDER_INVALID;
    }

    free_pages += block_size(order);

    buddy_free_block(idx, order);

    if (need_lock) { spinlock_release(&g_pmm_lock); spinlock_irq_restore(flags); }
}

// ============================================================================
// Initialization helpers
// ============================================================================

// Free a contiguous range of pages by splitting into largest aligned blocks
static void buddy_free_range(size_t first, size_t last) {
    size_t pos = first;
    while (pos < last) {
        // Find the largest order that fits: aligned and within range
        int max_order = 0;
        for (int o = BUDDY_MAX_ORDER; o >= 0; o--) {
            size_t sz = block_size(o);
            if ((pos & (sz - 1)) == 0 && pos + sz <= last) {
                max_order = o;
                break;
            }
        }

        page_order_map[pos] = (uint8_t)max_order;
        for (size_t i = 1; i < block_size(max_order); i++) {
            page_order_map[pos + i] = ORDER_INVALID;
        }
        free_list_push(max_order, pos);
        buddy_bit_toggle(pos, max_order);
        pos += block_size(max_order);
    }
}

// ============================================================================
// Public API
// ============================================================================

void pmm_init(uintptr_t ram_base, size_t ram_size, uintptr_t kernel_end) {
    pmm_base = ram_base;
    pmm_top = ram_base + ram_size;
    total_pages = (pmm_top - pmm_base) / PAGE_SIZE;

    // Place page_order_map right after kernel, page-aligned
    uintptr_t meta = (kernel_end + PAGE_SIZE - 1) & ~((uintptr_t)PAGE_SIZE - 1);
    page_order_map = (uint8_t*)meta;
    meta += total_pages;  // 1 byte per page

    // Compute buddy bitmap layout: for each order, count bits needed
    buddy_map_offsets[0] = 0;
    size_t total_bits = 0;
    for (int o = 0; o < BUDDY_NR_ORDERS; o++) {
        size_t bits = total_pages >> (o + 1);
        if (bits == 0) bits = 1;  // at least 1 bit per order
        buddy_map_offsets[o] = total_bits;
        total_bits += bits;
    }
    buddy_map_total_words = (total_bits + 31) / 32;

    // Align buddy_map placement
    meta = (meta + 3) & ~3UL;  // align to 4 bytes
    buddy_map = (uint32_t*)meta;
    meta += buddy_map_total_words * sizeof(uint32_t);

    // Round up metadata end to page boundary
    uintptr_t meta_end = (meta + PAGE_SIZE - 1) & ~((uintptr_t)PAGE_SIZE - 1);

    // Zero all metadata
    for (size_t i = 0; i < BUDDY_NR_ORDERS; i++) {
        free_lists[i] = NULL;
    }
    for (uintptr_t addr = (uintptr_t)page_order_map; addr < meta_end; addr += 8) {
        *(uint64_t*)addr = 0;
    }

    // Mark all metadata + kernel pages as reserved
    size_t reserved_pages = (meta_end - pmm_base) / PAGE_SIZE;
    for (size_t i = 0; i < reserved_pages; i++) {
        page_order_map[i] = ORDER_INVALID;
    }

    // Build free lists for the remaining pages
    if (reserved_pages < total_pages) {
        buddy_free_range(reserved_pages, total_pages);
    }
    free_pages = total_pages - reserved_pages;

    LOG_INFO0("PMM: Buddy allocator online.\n");
    LOG_INFO_U("  Total pages: ", total_pages);
    LOG_INFO_U("  Free pages:  ", free_pages);
    LOG_INFO_U("  Reserved:    ", reserved_pages);
    LOG_INFO_U("  Free memory: ", free_pages * PAGE_SIZE);
    LOG_INFO0(" bytes\n");
}

uintptr_t pmm_alloc_page(void) {
    return buddy_alloc(0);
}

void pmm_free_page(uintptr_t paddr) {
    if (paddr < pmm_base || paddr >= pmm_top) return;
    if ((paddr & (PAGE_SIZE - 1)) != 0) return;

    size_t idx = paddr_to_idx(paddr);
    int order = page_order_map[idx];
    if (order == ORDER_INVALID) return;
    buddy_free_internal(paddr, order);
}

uintptr_t pmm_alloc_pages(int order) {
    if (order < 0 || order > BUDDY_MAX_ORDER) return 0;
    return buddy_alloc(order);
}

void pmm_free_pages(uintptr_t paddr, int order) {
    if (order < 0 || order > BUDDY_MAX_ORDER) return;
    if (paddr < pmm_base || paddr >= pmm_top) return;
    buddy_free_internal(paddr, order);
}

size_t pmm_free_count(void) {
    return free_pages;
}

size_t pmm_total_count(void) {
    return total_pages;
}
