//
// Buddy-system physical page frame allocator.
// Manages all physical RAM, supporting single-page and contiguous multi-page
// allocations. Orders 0..10 allow up to 2^10 = 1024 pages (4 MB) contiguous.
//
// Free list nodes are embedded in the free pages themselves (BuddyNode).
// Per-page state distinguishes allocated blocks from free-list blocks.
//

#include "pmm.h"
#include "debug.h"
#include "spinlock.h"
#include <stdint.h>
#include <stddef.h>

#define BUDDY_NR_ORDERS  (BUDDY_MAX_ORDER + 1)
#define ORDER_INVALID    0xFF

typedef enum {
    PAGE_STATE_RESERVED = 0,
    PAGE_STATE_FREE_HEAD,
    PAGE_STATE_FREE_TAIL,
    PAGE_STATE_ALLOCATED_HEAD,
    PAGE_STATE_ALLOCATED_TAIL,
} PageState;

// Embedded free list node — stored at offset 0 of a free page
typedef struct BuddyNode {
    struct BuddyNode* next;
} BuddyNode;

// Per-order free list heads
static BuddyNode* free_lists[BUDDY_NR_ORDERS];

// Per-page order tracking: order of a free or allocated block head, or
// ORDER_INVALID for reserved and interior pages.
static uint8_t* page_order_map;
static uint8_t* page_state_map;
static uint16_t* page_ref_map;
static uint16_t* page_pin_map;
static uint16_t* page_cow_credit_map;
static uint8_t* page_cow_claim_map;
static uint8_t* page_kind_map;

// Managed range
static uintptr_t pmm_base = 0;
static uintptr_t pmm_top = 0;
static size_t total_pages = 0;
static size_t free_pages = 0;
static size_t first_managed_page = 0;
static size_t rejected_frees = 0;
static size_t committed_pages = 0;
static size_t system_reserve_pages = 0;
static int commit_pool_ready = 0;

// SMP-safe locking
static SpinLock g_pmm_lock;
static int pmm_smp_ready = 0;

void pmm_enable_smp(void) {
    pmm_smp_ready = 1;
}

int pmm_commit_pool_init(size_t reserve_pages) {
    int need_lock = pmm_smp_ready;
    uint64_t flags = 0;
    if (need_lock) flags = spinlock_acquire_irqsave(&g_pmm_lock);
    int result = -1;
    if (!commit_pool_ready && reserve_pages > 0 && reserve_pages < free_pages) {
        system_reserve_pages = reserve_pages;
        committed_pages = 0;
        commit_pool_ready = 1;
        result = 0;
    }
    if (need_lock) {
        spinlock_release(&g_pmm_lock);
        spinlock_irq_restore(flags);
    }
    return result;
}

int pmm_commit_reserve(size_t page_count) {
    if (page_count == 0) return 0;
    int need_lock = pmm_smp_ready;
    uint64_t flags = 0;
    if (need_lock) flags = spinlock_acquire_irqsave(&g_pmm_lock);
    int result = -1;
    if (commit_pool_ready && page_count <= SIZE_MAX - committed_pages
        && system_reserve_pages <= free_pages
        && committed_pages <= free_pages - system_reserve_pages
        && page_count <= free_pages - system_reserve_pages - committed_pages) {
        committed_pages += page_count;
        result = 0;
    }
    if (need_lock) {
        spinlock_release(&g_pmm_lock);
        spinlock_irq_restore(flags);
    }
    return result;
}

void pmm_commit_release(size_t page_count) {
    if (page_count == 0) return;
    int need_lock = pmm_smp_ready;
    uint64_t flags = 0;
    if (need_lock) flags = spinlock_acquire_irqsave(&g_pmm_lock);
    if (commit_pool_ready && page_count <= committed_pages) {
        committed_pages -= page_count;
    } else {
        rejected_frees++;
    }
    if (need_lock) {
        spinlock_release(&g_pmm_lock);
        spinlock_irq_restore(flags);
    }
}

void pmm_commit_restore(size_t page_count) {
    if (page_count == 0) return;
    int need_lock = pmm_smp_ready;
    uint64_t flags = 0;
    if (need_lock) flags = spinlock_acquire_irqsave(&g_pmm_lock);
    if (commit_pool_ready && page_count <= SIZE_MAX - committed_pages) {
        // The caller still owns the resident frame. Restoring its promise
        // before releasing that frame therefore cannot overcommit memory.
        committed_pages += page_count;
    } else {
        rejected_frees++;
    }
    if (need_lock) {
        spinlock_release(&g_pmm_lock);
        spinlock_irq_restore(flags);
    }
}

void pmm_commit_materialize(size_t page_count) {
    pmm_commit_release(page_count);
}

size_t pmm_commit_reserved_count(void) {
    int need_lock = pmm_smp_ready;
    uint64_t flags = 0;
    if (need_lock) flags = spinlock_acquire_irqsave(&g_pmm_lock);
    size_t count = committed_pages;
    if (need_lock) {
        spinlock_release(&g_pmm_lock);
        spinlock_irq_restore(flags);
    }
    return count;
}

size_t pmm_system_reserve_count(void) {
    int need_lock = pmm_smp_ready;
    uint64_t flags = 0;
    if (need_lock) flags = spinlock_acquire_irqsave(&g_pmm_lock);
    size_t count = system_reserve_pages;
    if (need_lock) {
        spinlock_release(&g_pmm_lock);
        spinlock_irq_restore(flags);
    }
    return count;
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

static void mark_block(size_t idx, int order, PageState head, PageState tail) {
    page_order_map[idx] = (uint8_t)order;
    page_state_map[idx] = (uint8_t)head;
    for (size_t i = 1; i < block_size(order); i++) {
        page_order_map[idx + i] = ORDER_INVALID;
        page_state_map[idx + i] = (uint8_t)tail;
    }
}

static int block_metadata_matches(size_t idx, int order,
                                  PageState head, PageState tail) {
    size_t pages = block_size(order);
    if (idx >= total_pages || pages > total_pages - idx
        || (idx & (pages - 1)) != 0
        || page_order_map[idx] != (uint8_t)order
        || page_state_map[idx] != (uint8_t)head) {
        return 0;
    }
    for (size_t i = 1; i < pages; i++) {
        if (page_order_map[idx + i] != ORDER_INVALID
            || page_state_map[idx + i] != (uint8_t)tail) {
            return 0;
        }
    }
    return 1;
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
static int free_list_remove(int order, size_t target_idx) {
    BuddyNode* target = (BuddyNode*)idx_to_paddr(target_idx);
    BuddyNode** pp = &free_lists[order];
    while (*pp) {
        if (*pp == target) {
            *pp = target->next;
            return 0;
        }
        pp = &(*pp)->next;
    }
    return -1;
}

static int free_list_contains(int order, size_t target_idx) {
    BuddyNode* target = (BuddyNode*)idx_to_paddr(target_idx);
    BuddyNode* node = free_lists[order];
    size_t visited = 0;
    while (node && visited++ < total_pages) {
        if (node == target) return 1;
        node = node->next;
    }
    return 0;
}

// ============================================================================
// Core allocation
// ============================================================================

typedef enum {
    PMM_ALLOC_KERNEL = 0,
    PMM_ALLOC_USER,
    PMM_ALLOC_COMMITTED,
} PmmAllocationClass;

static uintptr_t buddy_alloc(int order, PmmAllocationClass allocation_class) {
    int need_lock = pmm_smp_ready;
    uint64_t flags = 0;
    if (need_lock) flags = spinlock_acquire_irqsave(&g_pmm_lock);

    size_t requested_pages = block_size(order);
    if (commit_pool_ready) {
        size_t protected_pages = committed_pages;
        if (allocation_class == PMM_ALLOC_USER) {
            if (protected_pages > SIZE_MAX - system_reserve_pages) {
                if (need_lock) {
                    spinlock_release(&g_pmm_lock);
                    spinlock_irq_restore(flags);
                }
                return 0;
            }
            protected_pages += system_reserve_pages;
        } else if (allocation_class == PMM_ALLOC_COMMITTED) {
            if (committed_pages < requested_pages) {
                if (need_lock) {
                    spinlock_release(&g_pmm_lock);
                    spinlock_irq_restore(flags);
                }
                return 0;
            }
            protected_pages = committed_pages - requested_pages;
        }
        if (free_pages < requested_pages
            || free_pages - requested_pages < protected_pages) {
            if (need_lock) {
                spinlock_release(&g_pmm_lock);
                spinlock_irq_restore(flags);
            }
            return 0;
        }
    }

    // Find first available order >= requested
    int avail = order;
    while (avail < BUDDY_NR_ORDERS && free_lists[avail] == NULL) {
        avail++;
    }
    if (avail >= BUDDY_NR_ORDERS) {
        if (need_lock) { spinlock_release(&g_pmm_lock); spinlock_irq_restore(flags); }
        return 0;
    }

    size_t block = paddr_to_idx((uintptr_t)free_lists[avail]);
    if (!block_metadata_matches(block, avail, PAGE_STATE_FREE_HEAD,
                                PAGE_STATE_FREE_TAIL)
        || free_pages < requested_pages) {
        if (need_lock) { spinlock_release(&g_pmm_lock); spinlock_irq_restore(flags); }
        return 0;
    }
    (void)free_list_pop(avail);

    // Split down to requested order: keep one half as the working block,
    // and publish the buddy half as a lower-order free block.
    while (avail > order) {
        avail--;
        size_t buddy = block ^ block_size(avail);
        mark_block(buddy, avail, PAGE_STATE_FREE_HEAD, PAGE_STATE_FREE_TAIL);
        free_list_push(avail, buddy);
    }

    mark_block(block, order, PAGE_STATE_ALLOCATED_HEAD, PAGE_STATE_ALLOCATED_TAIL);
    for (size_t i = 0; i < requested_pages; i++) {
        page_ref_map[block + i] = 1;
        page_pin_map[block + i] = 0;
        page_cow_credit_map[block + i] = 0;
        page_cow_claim_map[block + i] = 0;
        page_kind_map[block + i] = PMM_FRAME_PRIVATE;
    }
    free_pages -= requested_pages;

    if (need_lock) { spinlock_release(&g_pmm_lock); spinlock_irq_restore(flags); }
    return idx_to_paddr(block);
}

static int buddy_free_internal(uintptr_t paddr, int order) {
    int need_lock = pmm_smp_ready;
    uint64_t flags = 0;
    if (need_lock) flags = spinlock_acquire_irqsave(&g_pmm_lock);

    int valid = order >= 0 && order <= BUDDY_MAX_ORDER
        && paddr >= pmm_base && paddr < pmm_top
        && (paddr & (PAGE_SIZE - 1)) == 0;
    if (!valid) {
        rejected_frees++;
        if (need_lock) { spinlock_release(&g_pmm_lock); spinlock_irq_restore(flags); }
        return -1;
    }

    size_t idx = paddr_to_idx(paddr);
    if (!block_metadata_matches(idx, order, PAGE_STATE_ALLOCATED_HEAD,
                                PAGE_STATE_ALLOCATED_TAIL)) {
        rejected_frees++;
        if (need_lock) { spinlock_release(&g_pmm_lock); spinlock_irq_restore(flags); }
        return -1;
    }
    for (size_t i = 0; i < block_size(order); i++) {
        if (page_ref_map[idx + i] != 0 || page_pin_map[idx + i] != 0
            || page_cow_credit_map[idx + i] != 0
            || page_cow_claim_map[idx + i] != 0) {
            rejected_frees++;
            if (need_lock) { spinlock_release(&g_pmm_lock); spinlock_irq_restore(flags); }
            return -1;
        }
    }

    // Preflight the full merge chain. A free head not present in its list is
    // corruption; reject without changing either block's metadata.
    size_t merged_idx = idx;
    int merged_order = order;
    while (merged_order < BUDDY_MAX_ORDER) {
        size_t buddy = merged_idx ^ block_size(merged_order);
        if (buddy >= total_pages
            || page_state_map[buddy] != PAGE_STATE_FREE_HEAD
            || page_order_map[buddy] != (uint8_t)merged_order) {
            break;
        }
        if (!block_metadata_matches(buddy, merged_order, PAGE_STATE_FREE_HEAD,
                                    PAGE_STATE_FREE_TAIL)
            || !free_list_contains(merged_order, buddy)) {
            rejected_frees++;
            if (need_lock) { spinlock_release(&g_pmm_lock); spinlock_irq_restore(flags); }
            return -1;
        }
        merged_idx &= ~block_size(merged_order);
        merged_order++;
    }

    size_t current_idx = idx;
    for (int current_order = order; current_order < merged_order; current_order++) {
        size_t buddy = current_idx ^ block_size(current_order);
        (void)free_list_remove(current_order, buddy);
        current_idx &= ~block_size(current_order);
    }

    mark_block(merged_idx, merged_order, PAGE_STATE_FREE_HEAD, PAGE_STATE_FREE_TAIL);
    for (size_t i = 0; i < block_size(merged_order); i++) {
        page_ref_map[merged_idx + i] = 0;
        page_pin_map[merged_idx + i] = 0;
        page_cow_credit_map[merged_idx + i] = 0;
        page_cow_claim_map[merged_idx + i] = 0;
        page_kind_map[merged_idx + i] = PMM_FRAME_FREE;
    }
    free_list_push(merged_order, merged_idx);
    free_pages += block_size(order);

    if (need_lock) { spinlock_release(&g_pmm_lock); spinlock_irq_restore(flags); }
    return 0;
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

        mark_block(pos, max_order, PAGE_STATE_FREE_HEAD, PAGE_STATE_FREE_TAIL);
        free_list_push(max_order, pos);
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
    pmm_smp_ready = 0;
    spinlock_init(&g_pmm_lock);
    rejected_frees = 0;
    committed_pages = 0;
    system_reserve_pages = 0;
    commit_pool_ready = 0;

    // Place page_order_map right after kernel, page-aligned
    uintptr_t meta = (kernel_end + PAGE_SIZE - 1) & ~((uintptr_t)PAGE_SIZE - 1);
    page_order_map = (uint8_t*)meta;
    meta += total_pages;  // 1 byte per page

    page_state_map = (uint8_t*)meta;
    meta += total_pages;  // 1 byte per page

    meta = (meta + _Alignof(uint16_t) - 1) & ~((uintptr_t)_Alignof(uint16_t) - 1);
    page_ref_map = (uint16_t*)meta;
    meta += total_pages * sizeof(uint16_t);

    page_pin_map = (uint16_t*)meta;
    meta += total_pages * sizeof(uint16_t);

    page_cow_credit_map = (uint16_t*)meta;
    meta += total_pages * sizeof(uint16_t);

    page_cow_claim_map = (uint8_t*)meta;
    meta += total_pages;

    page_kind_map = (uint8_t*)meta;
    meta += total_pages;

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
    first_managed_page = (meta_end - pmm_base) / PAGE_SIZE;
    for (size_t i = 0; i < first_managed_page; i++) {
        page_order_map[i] = ORDER_INVALID;
        page_state_map[i] = PAGE_STATE_RESERVED;
    }

    // Build free lists for the remaining pages
    if (first_managed_page < total_pages) {
        buddy_free_range(first_managed_page, total_pages);
    }
    free_pages = total_pages - first_managed_page;

    LOG_INFO0("PMM: Buddy allocator online.\n");
    LOG_INFO_U("  Total pages: ", total_pages);
    LOG_INFO_U("  Free pages:  ", free_pages);
    LOG_INFO_U("  Reserved:    ", first_managed_page);
    LOG_INFO_U("  Free memory bytes: ", free_pages * PAGE_SIZE);
}

uintptr_t pmm_alloc_page(void) {
    return buddy_alloc(0, PMM_ALLOC_KERNEL);
}

uintptr_t pmm_alloc_user_page(void) {
    return buddy_alloc(0, PMM_ALLOC_USER);
}

uintptr_t pmm_alloc_committed_page(void) {
    return buddy_alloc(0, PMM_ALLOC_COMMITTED);
}

void pmm_free_page(uintptr_t paddr) {
    if (pmm_frame_release(paddr) < 0) {
        LOG_WARN0("PMM: rejected invalid page free\n");
    }
}

uintptr_t pmm_alloc_pages(int order) {
    if (order < 0 || order > BUDDY_MAX_ORDER) return 0;
    return buddy_alloc(order, PMM_ALLOC_KERNEL);
}

void pmm_free_pages(uintptr_t paddr, int order) {
    if (order == 0) {
        pmm_free_page(paddr);
        return;
    }

    int need_lock = pmm_smp_ready;
    uint64_t flags = 0;
    if (need_lock) flags = spinlock_acquire_irqsave(&g_pmm_lock);
    int valid = order > 0 && order <= BUDDY_MAX_ORDER
        && paddr >= pmm_base && paddr < pmm_top
        && (paddr & (PAGE_SIZE - 1)) == 0;
    size_t idx = valid ? paddr_to_idx(paddr) : 0;
    if (valid) {
        valid = block_metadata_matches(idx, order, PAGE_STATE_ALLOCATED_HEAD,
                                       PAGE_STATE_ALLOCATED_TAIL);
    }
    if (valid) {
        for (size_t i = 0; i < block_size(order); i++) {
            if (page_ref_map[idx + i] != 1 || page_pin_map[idx + i] != 0
                || page_cow_credit_map[idx + i] != 0
                || page_cow_claim_map[idx + i] != 0) {
                valid = 0;
                break;
            }
        }
    }
    if (valid) {
        for (size_t i = 0; i < block_size(order); i++) page_ref_map[idx + i] = 0;
    } else {
        rejected_frees++;
    }
    if (need_lock) { spinlock_release(&g_pmm_lock); spinlock_irq_restore(flags); }

    if (!valid) {
        LOG_WARN0("PMM: rejected invalid block free\n");
        return;
    }
    if (buddy_free_internal(paddr, order) < 0) {
        LOG_WARN0("PMM: rejected invalid block free\n");
    }
}

static int frame_index_locked(uintptr_t paddr, size_t* out_idx) {
    if (paddr < pmm_base || paddr >= pmm_top
        || (paddr & (PAGE_SIZE - 1)) != 0) {
        return -1;
    }
    size_t idx = paddr_to_idx(paddr);
    if (page_state_map[idx] != PAGE_STATE_ALLOCATED_HEAD
        || page_order_map[idx] != 0) {
        return -1;
    }
    *out_idx = idx;
    return 0;
}

int pmm_frame_acquire(uintptr_t paddr) {
    uint64_t flags = spinlock_acquire_irqsave(&g_pmm_lock);
    size_t idx;
    int result = frame_index_locked(paddr, &idx);
    if (result == 0) {
        if (page_ref_map[idx] == 0 || page_ref_map[idx] == UINT16_MAX) result = -1;
        else page_ref_map[idx]++;
    }
    spinlock_release(&g_pmm_lock);
    spinlock_irq_restore(flags);
    return result;
}

int pmm_frame_release(uintptr_t paddr) {
    uint64_t flags = spinlock_acquire_irqsave(&g_pmm_lock);
    size_t idx;
    int result = frame_index_locked(paddr, &idx);
    int free_now = 0;
    if (result == 0) {
        if (page_ref_map[idx] == 0 || page_cow_credit_map[idx] != 0
            || page_cow_claim_map[idx] != 0) {
            result = -1;
        } else {
            page_ref_map[idx]--;
            free_now = page_ref_map[idx] == 0 && page_pin_map[idx] == 0;
        }
    }
    if (result < 0) rejected_frees++;
    spinlock_release(&g_pmm_lock);
    spinlock_irq_restore(flags);
    if (result == 0 && free_now) result = buddy_free_internal(paddr, 0);
    return result;
}

int pmm_frame_share(uintptr_t paddr, int committed_private) {
    uint64_t flags = spinlock_acquire_irqsave(&g_pmm_lock);
    size_t idx;
    int result = frame_index_locked(paddr, &idx);
    if (result == 0) {
        if (page_ref_map[idx] == 0 || page_ref_map[idx] == UINT16_MAX
            || (committed_private
                && page_cow_credit_map[idx] == UINT16_MAX)) {
            result = -1;
        } else {
            page_ref_map[idx]++;
            if (committed_private) page_cow_credit_map[idx]++;
        }
    }
    spinlock_release(&g_pmm_lock);
    spinlock_irq_restore(flags);
    return result;
}

void pmm_frame_share_rollback(uintptr_t paddr, int committed_private) {
    uint64_t flags = spinlock_acquire_irqsave(&g_pmm_lock);
    size_t idx;
    int valid = frame_index_locked(paddr, &idx) == 0;
    uint16_t claims = valid && page_cow_claim_map[idx] != 0 ? 1U : 0U;
    if (valid && page_ref_map[idx] > claims) {
        uint16_t mappings_after = page_ref_map[idx] - claims - 1U;
        uint16_t desired_credits = mappings_after > 0
            ? (uint16_t)(mappings_after - 1U) : 0U;
        if (committed_private
            && page_cow_credit_map[idx] > desired_credits) {
            page_cow_credit_map[idx]--;
        } else if (committed_private) {
            committed_pages++;
        }
        page_ref_map[idx]--;
    } else {
        rejected_frees++;
    }
    spinlock_release(&g_pmm_lock);
    spinlock_irq_restore(flags);
}

int pmm_frame_mapping_release(uintptr_t paddr) {
    uint64_t flags = spinlock_acquire_irqsave(&g_pmm_lock);
    size_t idx;
    int result = frame_index_locked(paddr, &idx);
    int free_now = 0;
    if (result == 0) {
        uint16_t claims = page_cow_claim_map[idx] != 0 ? 1U : 0U;
        if (page_ref_map[idx] <= claims) {
            result = -1;
        } else {
            uint16_t mappings_after = page_ref_map[idx] - claims - 1U;
            // The claim's extra reference is already excluded above. Its
            // mapping may be the one being removed by COW publication; do not
            // subtract it again and steal a remaining mapper's credit. Keep
            // conservative credit until the outstanding claim finishes.
            uint16_t desired_credits = mappings_after > 0
                ? (uint16_t)(mappings_after - 1U) : 0U;
            uint16_t released = page_cow_credit_map[idx] > desired_credits
                ? (uint16_t)(page_cow_credit_map[idx] - desired_credits) : 0U;
            if (released > committed_pages) {
                result = -1;
            } else {
                page_ref_map[idx]--;
                page_cow_credit_map[idx] -= released;
                committed_pages -= released;
                free_now = page_ref_map[idx] == 0
                    && page_pin_map[idx] == 0;
            }
        }
    }
    if (result < 0) rejected_frees++;
    spinlock_release(&g_pmm_lock);
    spinlock_irq_restore(flags);
    if (result == 0 && free_now) result = buddy_free_internal(paddr, 0);
    return result;
}

int pmm_cow_claim(uintptr_t paddr) {
    uint64_t flags = spinlock_acquire_irqsave(&g_pmm_lock);
    size_t idx;
    int result = frame_index_locked(paddr, &idx);
    if (result == 0) {
        if (page_cow_claim_map[idx] != 0) {
            result = 1;
        } else if (page_kind_map[idx] != PMM_FRAME_PRIVATE
            || page_cow_credit_map[idx] == 0
            || page_ref_map[idx] == UINT16_MAX) {
            result = -1;
        } else {
            page_cow_credit_map[idx]--;
            page_cow_claim_map[idx] = 1;
            page_ref_map[idx]++;
        }
    }
    spinlock_release(&g_pmm_lock);
    spinlock_irq_restore(flags);
    return result;
}

void pmm_cow_claim_commit(uintptr_t paddr) {
    uint64_t flags = spinlock_acquire_irqsave(&g_pmm_lock);
    size_t idx;
    int valid = frame_index_locked(paddr, &idx) == 0
        && page_cow_claim_map[idx] != 0 && page_ref_map[idx] > 0
        && committed_pages > 0;
    int free_now = 0;
    if (valid) {
        page_cow_claim_map[idx] = 0;
        page_ref_map[idx]--;
        committed_pages--;
        free_now = page_ref_map[idx] == 0 && page_pin_map[idx] == 0;
    } else {
        rejected_frees++;
    }
    spinlock_release(&g_pmm_lock);
    spinlock_irq_restore(flags);
    if (free_now) (void)buddy_free_internal(paddr, 0);
}

void pmm_cow_claim_abort(uintptr_t paddr) {
    uint64_t flags = spinlock_acquire_irqsave(&g_pmm_lock);
    size_t idx;
    int valid = frame_index_locked(paddr, &idx) == 0
        && page_cow_claim_map[idx] != 0 && page_ref_map[idx] > 0;
    int free_now = 0;
    if (valid) {
        page_cow_claim_map[idx] = 0;
        page_ref_map[idx]--;
        uint16_t desired_credits = page_ref_map[idx] > 0
            ? (uint16_t)(page_ref_map[idx] - 1U) : 0U;
        if (page_cow_credit_map[idx] < desired_credits) {
            page_cow_credit_map[idx]++;
        } else if (committed_pages > 0) {
            committed_pages--;
        } else {
            rejected_frees++;
        }
        free_now = page_ref_map[idx] == 0 && page_pin_map[idx] == 0;
    } else {
        rejected_frees++;
    }
    spinlock_release(&g_pmm_lock);
    spinlock_irq_restore(flags);
    if (free_now) (void)buddy_free_internal(paddr, 0);
}

int pmm_frame_pin(uintptr_t paddr) {
    uint64_t flags = spinlock_acquire_irqsave(&g_pmm_lock);
    size_t idx;
    int result = frame_index_locked(paddr, &idx);
    if (result == 0) {
        if (page_ref_map[idx] == 0 || page_pin_map[idx] == UINT16_MAX) result = -1;
        else page_pin_map[idx]++;
    }
    spinlock_release(&g_pmm_lock);
    spinlock_irq_restore(flags);
    return result;
}

int pmm_frame_unpin(uintptr_t paddr) {
    uint64_t flags = spinlock_acquire_irqsave(&g_pmm_lock);
    size_t idx;
    int result = frame_index_locked(paddr, &idx);
    int free_now = 0;
    if (result == 0) {
        if (page_pin_map[idx] == 0) result = -1;
        else {
            page_pin_map[idx]--;
            free_now = page_pin_map[idx] == 0 && page_ref_map[idx] == 0;
        }
    }
    spinlock_release(&g_pmm_lock);
    spinlock_irq_restore(flags);
    if (result == 0 && free_now) result = buddy_free_internal(paddr, 0);
    return result;
}

int pmm_frame_set_kind(uintptr_t paddr, PmmFrameKind kind) {
    uint64_t flags = spinlock_acquire_irqsave(&g_pmm_lock);
    size_t idx;
    int result = frame_index_locked(paddr, &idx);
    if (result == 0) page_kind_map[idx] = (uint8_t)kind;
    spinlock_release(&g_pmm_lock);
    spinlock_irq_restore(flags);
    return result;
}

static uint32_t frame_counter(uintptr_t paddr, int pin) {
    uint64_t flags = spinlock_acquire_irqsave(&g_pmm_lock);
    size_t idx;
    uint32_t result = frame_index_locked(paddr, &idx) == 0
        ? (pin ? page_pin_map[idx] : page_ref_map[idx]) : 0;
    spinlock_release(&g_pmm_lock);
    spinlock_irq_restore(flags);
    return result;
}

uint32_t pmm_frame_refcount(uintptr_t paddr) {
    return frame_counter(paddr, 0);
}

uint32_t pmm_frame_pincount(uintptr_t paddr) {
    return frame_counter(paddr, 1);
}

PmmFrameKind pmm_frame_kind(uintptr_t paddr) {
    uint64_t flags = spinlock_acquire_irqsave(&g_pmm_lock);
    size_t idx;
    PmmFrameKind result = frame_index_locked(paddr, &idx) == 0
        ? (PmmFrameKind)page_kind_map[idx] : PMM_FRAME_FREE;
    spinlock_release(&g_pmm_lock);
    spinlock_irq_restore(flags);
    return result;
}

static int pmm_check_invariants_locked(void) {
    if (!page_order_map || !page_state_map || first_managed_page > total_pages
        || free_pages > total_pages - first_managed_page) {
        return -1;
    }

    for (size_t idx = 0; idx < first_managed_page; idx++) {
        if (page_order_map[idx] != ORDER_INVALID
            || page_state_map[idx] != PAGE_STATE_RESERVED) {
            return -1;
        }
    }

    size_t idx = first_managed_page;
    while (idx < total_pages) {
        PageState state = (PageState)page_state_map[idx];
        if (state != PAGE_STATE_FREE_HEAD && state != PAGE_STATE_ALLOCATED_HEAD) {
            return -1;
        }
        int order = page_order_map[idx];
        if (order < 0 || order > BUDDY_MAX_ORDER) return -1;
        PageState tail = state == PAGE_STATE_FREE_HEAD
            ? PAGE_STATE_FREE_TAIL : PAGE_STATE_ALLOCATED_TAIL;
        if (!block_metadata_matches(idx, order, state, tail)) return -1;

        for (size_t i = 0; i < block_size(order); i++) {
            if (state == PAGE_STATE_FREE_HEAD) {
                if (page_ref_map[idx + i] != 0 || page_pin_map[idx + i] != 0
                    || page_cow_credit_map[idx + i] != 0
                    || page_cow_claim_map[idx + i] != 0
                    || page_kind_map[idx + i] != PMM_FRAME_FREE) {
                    return -1;
                }
            } else if ((page_ref_map[idx + i] == 0
                        && page_pin_map[idx + i] == 0)
                       || page_cow_claim_map[idx + i] > 1
                       || page_cow_credit_map[idx + i]
                            > page_ref_map[idx + i]) {
                // A zero-reference allocated frame may exist only while the
                // final-release path is transitioning it back to the buddy.
                return -1;
            }
        }

        if (state == PAGE_STATE_FREE_HEAD && order < BUDDY_MAX_ORDER) {
            size_t buddy = idx ^ block_size(order);
            if (buddy < total_pages
                && page_state_map[buddy] == PAGE_STATE_FREE_HEAD
                && page_order_map[buddy] == (uint8_t)order) {
                return -1;
            }
        }
        idx += block_size(order);
    }

    size_t listed_free_pages = 0;
    for (int order = 0; order < BUDDY_NR_ORDERS; order++) {
        BuddyNode* node = free_lists[order];
        size_t visited = 0;
        while (node) {
            if (visited++ >= total_pages) return -1;
            uintptr_t paddr = (uintptr_t)node;
            if (paddr < pmm_base || paddr >= pmm_top
                || (paddr & (PAGE_SIZE - 1)) != 0) {
                return -1;
            }
            size_t node_idx = paddr_to_idx(paddr);
            if (!block_metadata_matches(node_idx, order, PAGE_STATE_FREE_HEAD,
                                        PAGE_STATE_FREE_TAIL)) {
                return -1;
            }
            if (listed_free_pages > free_pages
                || block_size(order) > free_pages - listed_free_pages) {
                return -1;
            }
            listed_free_pages += block_size(order);
            node = node->next;
        }
    }
    return listed_free_pages == free_pages ? 0 : -1;
}

int pmm_check_invariants(void) {
    int need_lock = pmm_smp_ready;
    uint64_t flags = 0;
    if (need_lock) flags = spinlock_acquire_irqsave(&g_pmm_lock);
    int result = pmm_check_invariants_locked();
    if (need_lock) { spinlock_release(&g_pmm_lock); spinlock_irq_restore(flags); }
    return result;
}

size_t pmm_free_count(void) {
    int need_lock = pmm_smp_ready;
    uint64_t flags = 0;
    if (need_lock) flags = spinlock_acquire_irqsave(&g_pmm_lock);
    size_t result = free_pages;
    if (need_lock) { spinlock_release(&g_pmm_lock); spinlock_irq_restore(flags); }
    return result;
}

size_t pmm_total_count(void) {
    return total_pages;
}

size_t pmm_rejected_free_count(void) {
    int need_lock = pmm_smp_ready;
    uint64_t flags = 0;
    if (need_lock) flags = spinlock_acquire_irqsave(&g_pmm_lock);
    size_t result = rejected_frees;
    if (need_lock) { spinlock_release(&g_pmm_lock); spinlock_irq_restore(flags); }
    return result;
}
