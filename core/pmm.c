//
// Buddy-system physical page frame allocator.
// Manages all physical RAM, supporting single-page and contiguous multi-page
// allocations. Orders 0..10 allow up to 2^10 = 1024 pages (4 MB) contiguous.
//
// Free list nodes are embedded in the free pages themselves (BuddyNode).
// Per-page state distinguishes allocated blocks from free-list blocks.
//

#include "pmm.h"
#include "physical_access.h"
#include "debug.h"
#include "spinlock.h"
#ifndef NEVA_HOST_TEST
#include "arch_cpu.h"
#endif
#include <stdint.h>
#include <stddef.h>

#define BUDDY_NR_ORDERS  (BUDDY_MAX_ORDER + 1)
#define ORDER_INVALID    0xFF
#define PMM_PCP_MAX_CPUS 8U
#define PMM_PCP_CAPACITY 32U
#define PMM_PCP_BATCH    16U

typedef enum {
    PAGE_STATE_RESERVED = 0,
    PAGE_STATE_FREE_HEAD,
    PAGE_STATE_FREE_TAIL,
    PAGE_STATE_ALLOCATED_HEAD,
    PAGE_STATE_ALLOCATED_TAIL,
    PAGE_STATE_PCP,
} PageState;

#define BUDDY_FREE_MAGIC 0x4E45564146524545ULL

// Embedded free list node — stored at offset 0 of a free page
typedef struct BuddyNode {
    struct BuddyNode* prev;
    struct BuddyNode* next;
    uint64_t magic;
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

// Packed indices preserve physical PFN alignment; merge checks enforce bank boundaries.
typedef struct { uintptr_t base; size_t pages, first; } PmmBank;
static PmmBank g_banks[BOOT_RAM_BANKS];
static size_t g_bank_count, g_physical_pages;
static size_t total_pages = 0;
static size_t free_pages = 0;
static size_t reserved_pages = 0;
static size_t rejected_frees = 0;
static size_t committed_pages = 0;
static size_t system_reserve_pages = 0;
static int commit_pool_ready = 0;

// SMP-safe locking
static SpinLock g_pmm_lock;
static int pmm_smp_ready = 0;

// Per-CPU order-0 page magazines (PCP) to eliminate g_pmm_lock contention on
// hot single-page allocation/free paths. Lock hierarchy: g_pmm_lock -> pcp.lock.
typedef struct {
    _Alignas(64) SpinLock lock;
    uint32_t count;
    uintptr_t pages[PMM_PCP_CAPACITY];
} PmmPcpCache;

static PmmPcpCache g_pcp[PMM_PCP_MAX_CPUS];
static size_t g_pcp_cached_pages = 0;

static inline uint32_t pmm_current_cpu_index(void) {
#ifdef NEVA_HOST_TEST
    return 0U;
#else
    uint64_t id = arch_cpu_read_id();
    return (uint32_t)(id < PMM_PCP_MAX_CPUS ? id : (id % PMM_PCP_MAX_CPUS));
#endif
}

static void pmm_pcp_drain_all_locked(void);

static inline int pmm_below_user_headroom_locked(size_t extra_requested) {
    if (!commit_pool_ready) return 0;
    if (committed_pages > SIZE_MAX - system_reserve_pages) return 1;
    size_t floor_pages = committed_pages + system_reserve_pages;
    if (free_pages < extra_requested) return 1;
    return (free_pages - extra_requested) < floor_pages;
}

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
    if (commit_pool_ready && page_count <= SIZE_MAX - committed_pages) {
        if (system_reserve_pages > free_pages
            || committed_pages > free_pages - system_reserve_pages
            || page_count > free_pages - system_reserve_pages - committed_pages) {
            if (__atomic_load_n(&g_pcp_cached_pages, __ATOMIC_RELAXED) > 0) {
                pmm_pcp_drain_all_locked();
            }
        }
        if (system_reserve_pages <= free_pages
            && committed_pages <= free_pages - system_reserve_pages
            && page_count <= free_pages - system_reserve_pages - committed_pages) {
            committed_pages += page_count;
            result = 0;
        }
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
        if (pmm_below_user_headroom_locked(0)
            && __atomic_load_n(&g_pcp_cached_pages, __ATOMIC_RELAXED) > 0) {
            pmm_pcp_drain_all_locked();
        }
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

static size_t paddr_to_idx(uintptr_t paddr) {
    if (paddr & (PAGE_SIZE - 1)) return SIZE_MAX;
    for (size_t i = 0; i < g_bank_count; i++) {
        PmmBank bank = g_banks[i];
        if (paddr >= bank.base && (paddr - bank.base) / PAGE_SIZE < bank.pages)
            return bank.first + (paddr - bank.base) / PAGE_SIZE;
    }
    return SIZE_MAX;
}

static uintptr_t idx_to_paddr(size_t idx) {
    for (size_t i = 0; i < g_bank_count; i++) {
        PmmBank bank = g_banks[i];
        if (idx >= bank.first && idx - bank.first < bank.pages)
            return bank.base + (idx - bank.first) * PAGE_SIZE;
    }
    return 0;
}

static int block_in_bank(size_t idx, size_t pages) {
    for (size_t i = 0; i < g_bank_count; i++) {
        PmmBank bank = g_banks[i];
        if (idx >= bank.first && idx - bank.first < bank.pages)
            return pages <= bank.pages - (idx - bank.first);
    }
    return 0;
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
    if (idx >= total_pages || pages > total_pages - idx || !block_in_bank(idx, pages)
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
    BuddyNode* node = physical_to_kernel(idx_to_paddr(idx));
    BuddyNode* head = free_lists[order];
    node->prev = NULL;
    node->next = head;
    node->magic = BUDDY_FREE_MAGIC;
    if (head) head->prev = node;
    free_lists[order] = node;
}

static inline size_t free_list_pop(int order) {
    BuddyNode* node = free_lists[order];
    if (!node) return (size_t)-1;
    BuddyNode* next = node->next;
    if (next) next->prev = NULL;
    free_lists[order] = next;
    node->prev = NULL;
    node->next = NULL;
    node->magic = 0;
    return paddr_to_idx(kernel_to_physical(node));
}

// Remove a specific node from a free list (needed for buddy merge)
static int free_list_remove(int order, size_t target_idx) {
    BuddyNode* target = physical_to_kernel(idx_to_paddr(target_idx));
    if (target->magic != BUDDY_FREE_MAGIC) return -1;
    if (target->prev) {
        if (target->prev->next != target) return -1;
        target->prev->next = target->next;
    } else {
        if (free_lists[order] != target) return -1;
        free_lists[order] = target->next;
    }
    if (target->next) {
        if (target->next->prev != target) return -1;
        target->next->prev = target->prev;
    }
    target->prev = NULL;
    target->next = NULL;
    target->magic = 0;
    return 0;
}

static int free_list_contains(int order, size_t target_idx) {
    BuddyNode* target = physical_to_kernel(idx_to_paddr(target_idx));
    if (target->magic != BUDDY_FREE_MAGIC) return 0;
    if (target->prev == NULL) {
        if (free_lists[order] != target) return 0;
    } else if (target->prev->next != target) {
        return 0;
    }
    if (target->next != NULL && target->next->prev != target) return 0;
    return 1;
}

// ============================================================================
// Core allocation
// ============================================================================

typedef enum {
    PMM_ALLOC_KERNEL = 0,
    PMM_ALLOC_USER,
    PMM_ALLOC_COMMITTED,
} PmmAllocationClass;

static uintptr_t buddy_alloc_locked(int order,
                                    PmmAllocationClass allocation_class) {
    size_t requested_pages = block_size(order);
    for (int attempt = 0; attempt < 2; attempt++) {
        int headroom_ok = 1;
        if (commit_pool_ready) {
            size_t protected_pages = committed_pages;
            if (allocation_class == PMM_ALLOC_USER) {
                if (protected_pages > SIZE_MAX - system_reserve_pages) {
                    return 0;
                }
                protected_pages += system_reserve_pages;
            } else if (allocation_class == PMM_ALLOC_COMMITTED) {
                if (committed_pages < requested_pages) return 0;
                protected_pages = committed_pages - requested_pages;
            }
            if (free_pages < requested_pages
                || free_pages - requested_pages < protected_pages) {
                headroom_ok = 0;
            }
        }

        int avail = order;
        if (headroom_ok) {
            while (avail < BUDDY_NR_ORDERS && free_lists[avail] == NULL) {
                avail++;
            }
        }
        if (!headroom_ok || avail >= BUDDY_NR_ORDERS) {
            if (attempt == 0
                && __atomic_load_n(&g_pcp_cached_pages, __ATOMIC_RELAXED) > 0) {
                pmm_pcp_drain_all_locked();
                continue;
            }
            return 0;
        }

        // Preserve the invariant: whenever free_pages drops below
        // committed_pages + system_reserve_pages, all PCP magazines must be
        // empty so lockless PMM_ALLOC_USER pops cannot steal reserve/commit.
        if (commit_pool_ready && allocation_class != PMM_ALLOC_USER
            && pmm_below_user_headroom_locked(requested_pages)
            && __atomic_load_n(&g_pcp_cached_pages, __ATOMIC_RELAXED) > 0) {
            pmm_pcp_drain_all_locked();
            avail = order;
            while (avail < BUDDY_NR_ORDERS && free_lists[avail] == NULL) {
                avail++;
            }
            if (avail >= BUDDY_NR_ORDERS) return 0;
        }

        size_t block = paddr_to_idx(kernel_to_physical(free_lists[avail]));
        if (!block_metadata_matches(block, avail, PAGE_STATE_FREE_HEAD,
                                    PAGE_STATE_FREE_TAIL)
            || free_pages < requested_pages) {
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

        mark_block(block, order, PAGE_STATE_ALLOCATED_HEAD,
                   PAGE_STATE_ALLOCATED_TAIL);
        for (size_t i = 0; i < requested_pages; i++) {
            page_ref_map[block + i] = 1;
            page_pin_map[block + i] = 0;
            page_cow_credit_map[block + i] = 0;
            page_cow_claim_map[block + i] = 0;
            page_kind_map[block + i] = PMM_FRAME_PRIVATE;
        }
        free_pages -= requested_pages;
        return idx_to_paddr(block);
    }
    return 0;
}

static uintptr_t buddy_alloc(int order, PmmAllocationClass allocation_class) {
    int need_lock = pmm_smp_ready;
    uint64_t flags = 0;
    if (need_lock) flags = spinlock_acquire_irqsave(&g_pmm_lock);
    uintptr_t paddr = buddy_alloc_locked(order, allocation_class);
    if (need_lock) {
        spinlock_release(&g_pmm_lock);
        spinlock_irq_restore(flags);
    }
    return paddr;
}

static int buddy_free_locked(uintptr_t paddr, int order) {
    int valid = order >= 0 && order <= BUDDY_MAX_ORDER
        && paddr_to_idx(paddr) != SIZE_MAX
        && (paddr & (PAGE_SIZE - 1)) == 0;
    if (!valid) {
        rejected_frees++;
        return -1;
    }

    size_t idx = paddr_to_idx(paddr);
    if (!block_metadata_matches(idx, order, PAGE_STATE_ALLOCATED_HEAD,
                                PAGE_STATE_ALLOCATED_TAIL)) {
        rejected_frees++;
        return -1;
    }
    for (size_t i = 0; i < block_size(order); i++) {
        if (page_ref_map[idx + i] != 0 || page_pin_map[idx + i] != 0
            || page_cow_credit_map[idx + i] != 0
            || page_cow_claim_map[idx + i] != 0) {
            rejected_frees++;
            return -1;
        }
    }

    // Preflight the full merge chain. A free head not present in its list is
    // corruption; reject without changing either block's metadata.
    size_t merged_idx = idx;
    int merged_order = order;
    while (merged_order < BUDDY_MAX_ORDER) {
        size_t buddy = merged_idx ^ block_size(merged_order);
        if (!block_in_bank(merged_idx < buddy ? merged_idx : buddy, block_size(merged_order + 1))
            || buddy >= total_pages
            || page_state_map[buddy] != PAGE_STATE_FREE_HEAD
            || page_order_map[buddy] != (uint8_t)merged_order) {
            break;
        }
        if (!block_metadata_matches(buddy, merged_order, PAGE_STATE_FREE_HEAD,
                                    PAGE_STATE_FREE_TAIL)
            || !free_list_contains(merged_order, buddy)) {
            rejected_frees++;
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
    // Merged buddies already carry cleared ref/pin/cow/free-kind metadata.
    for (size_t i = 0; i < block_size(order); i++) {
        page_ref_map[idx + i] = 0;
        page_pin_map[idx + i] = 0;
        page_cow_credit_map[idx + i] = 0;
        page_cow_claim_map[idx + i] = 0;
        page_kind_map[idx + i] = PMM_FRAME_FREE;
    }
    free_list_push(merged_order, merged_idx);
    free_pages += block_size(order);
    return 0;
}

static int buddy_free_internal(uintptr_t paddr, int order) {
    int need_lock = pmm_smp_ready;
    uint64_t flags = 0;
    if (need_lock) flags = spinlock_acquire_irqsave(&g_pmm_lock);
    int result = buddy_free_locked(paddr, order);
    if (need_lock) { spinlock_release(&g_pmm_lock); spinlock_irq_restore(flags); }
    return result;
}

static void pmm_pcp_drain_all_locked(void) {
    for (uint32_t cpu = 0; cpu < PMM_PCP_MAX_CPUS; cpu++) {
        PmmPcpCache* pcp = &g_pcp[cpu];
        uintptr_t drained[PMM_PCP_CAPACITY];
        uint32_t count = 0;
        spinlock_acquire(&pcp->lock);
        count = pcp->count;
        for (uint32_t i = 0; i < count; i++) {
            drained[i] = pcp->pages[i];
        }
        pcp->count = 0;
        if (count > 0) {
            __atomic_fetch_sub(&g_pcp_cached_pages, count, __ATOMIC_RELAXED);
        }
        spinlock_release(&pcp->lock);

        for (uint32_t i = 0; i < count; i++) {
            size_t idx = paddr_to_idx(drained[i]);
            if (idx != SIZE_MAX) {
                page_order_map[idx] = 0;
                page_state_map[idx] = PAGE_STATE_ALLOCATED_HEAD;
                page_ref_map[idx] = 0;
                page_pin_map[idx] = 0;
                page_cow_credit_map[idx] = 0;
                page_cow_claim_map[idx] = 0;
                (void)buddy_free_locked(drained[i], 0);
            }
        }
    }
}

static int pcp_or_buddy_free_locked(uintptr_t paddr) {
    if (!pmm_smp_ready || pmm_below_user_headroom_locked(0)) {
        return buddy_free_locked(paddr, 0);
    }
    size_t idx = paddr_to_idx(paddr);
    if (idx == SIZE_MAX || (paddr & (PAGE_SIZE - 1)) != 0
        || !block_metadata_matches(idx, 0, PAGE_STATE_ALLOCATED_HEAD,
                                   PAGE_STATE_ALLOCATED_TAIL)
        || page_ref_map[idx] != 0 || page_pin_map[idx] != 0
        || page_cow_credit_map[idx] != 0 || page_cow_claim_map[idx] != 0) {
        rejected_frees++;
        return -1;
    }

    PmmPcpCache* pcp = &g_pcp[pmm_current_cpu_index()];
    uintptr_t drained[PMM_PCP_BATCH];
    uint32_t drain_count = 0;

    spinlock_acquire(&pcp->lock);
    if (pcp->count >= PMM_PCP_CAPACITY) {
        for (uint32_t i = 0; i < PMM_PCP_BATCH; i++) {
            drained[i] = pcp->pages[--pcp->count];
        }
        drain_count = PMM_PCP_BATCH;
        __atomic_fetch_sub(&g_pcp_cached_pages, drain_count, __ATOMIC_RELAXED);
    }
    page_order_map[idx] = 0;
    page_state_map[idx] = PAGE_STATE_PCP;
    page_kind_map[idx] = PMM_FRAME_FREE;
    pcp->pages[pcp->count++] = paddr;
    __atomic_fetch_add(&g_pcp_cached_pages, 1U, __ATOMIC_RELAXED);
    spinlock_release(&pcp->lock);

    for (uint32_t i = 0; i < drain_count; i++) {
        size_t d_idx = paddr_to_idx(drained[i]);
        if (d_idx != SIZE_MAX) {
            page_order_map[d_idx] = 0;
            page_state_map[d_idx] = PAGE_STATE_ALLOCATED_HEAD;
            page_ref_map[d_idx] = 0;
            page_pin_map[d_idx] = 0;
            page_cow_credit_map[d_idx] = 0;
            page_cow_claim_map[d_idx] = 0;
            (void)buddy_free_locked(drained[i], 0);
        }
    }
    return 0;
}

static uintptr_t pcp_alloc_order0(PmmAllocationClass allocation_class) {
    if (!pmm_smp_ready) {
        return buddy_alloc(0, allocation_class);
    }
    if (commit_pool_ready && allocation_class == PMM_ALLOC_COMMITTED
        && __atomic_load_n(&committed_pages, __ATOMIC_ACQUIRE) == 0) {
        return buddy_alloc(0, allocation_class);
    }

    uint32_t cpu = pmm_current_cpu_index();
    PmmPcpCache* pcp = &g_pcp[cpu];
    uint64_t pcp_flags = spinlock_acquire_irqsave(&pcp->lock);
    if (pcp->count > 0) {
        uintptr_t paddr = pcp->pages[--pcp->count];
        __atomic_fetch_sub(&g_pcp_cached_pages, 1U, __ATOMIC_RELAXED);
        size_t idx = paddr_to_idx(paddr);
        page_order_map[idx] = 0;
        page_state_map[idx] = PAGE_STATE_ALLOCATED_HEAD;
        page_ref_map[idx] = 1;
        page_pin_map[idx] = 0;
        page_cow_credit_map[idx] = 0;
        page_cow_claim_map[idx] = 0;
        page_kind_map[idx] = PMM_FRAME_PRIVATE;
        spinlock_release(&pcp->lock);
        spinlock_irq_restore(pcp_flags);
        return paddr;
    }
    spinlock_release(&pcp->lock);
    spinlock_irq_restore(pcp_flags);

    uint64_t flags = spinlock_acquire_irqsave(&g_pmm_lock);
    uintptr_t result = buddy_alloc_locked(0, allocation_class);
    if (result != 0) {
        // Batch-refill PCP magazine with surplus pages above commit+reserve.
        uintptr_t refill[PMM_PCP_BATCH - 1U];
        uint32_t refilled = 0;
        for (uint32_t i = 0; i < PMM_PCP_BATCH - 1U; i++) {
            if (pmm_below_user_headroom_locked(PMM_PCP_BATCH + 1U)) break;
            uintptr_t extra = buddy_alloc_locked(0, PMM_ALLOC_USER);
            if (extra == 0) break;
            refill[refilled++] = extra;
        }
        if (refilled > 0) {
            uint32_t pushed = 0;
            spinlock_acquire(&pcp->lock);
            while (pushed < refilled && pcp->count < PMM_PCP_CAPACITY) {
                uintptr_t p = refill[pushed++];
                size_t idx = paddr_to_idx(p);
                page_order_map[idx] = 0;
                page_state_map[idx] = PAGE_STATE_PCP;
                page_ref_map[idx] = 0;
                page_kind_map[idx] = PMM_FRAME_FREE;
                pcp->pages[pcp->count++] = p;
            }
            if (pushed > 0) {
                __atomic_fetch_add(&g_pcp_cached_pages, pushed,
                                   __ATOMIC_RELAXED);
            }
            spinlock_release(&pcp->lock);
            for (uint32_t i = pushed; i < refilled; i++) {
                size_t idx = paddr_to_idx(refill[i]);
                page_ref_map[idx] = 0;
                (void)buddy_free_locked(refill[i], 0);
            }
        }
    }
    spinlock_release(&g_pmm_lock);
    spinlock_irq_restore(flags);
    return result;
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

static size_t map_slots(const BootMemoryMap* map) {
    if (!map || !map->bank_count || map->bank_count > BOOT_RAM_BANKS
        || map->reserved_count > BOOT_RAM_RESERVATIONS) return 0;
    size_t slots = 0;
    for (size_t i = 0; i < map->bank_count; i++) {
        BootRamRange r = map->banks[i];
        if (!r.size || (r.base & (PAGE_SIZE - 1)) || (r.size & (PAGE_SIZE - 1))
            || r.size > UINTPTR_MAX - r.base) return 0;
        for (size_t j = 0; j < i; j++) {
            BootRamRange other = map->banks[j];
            if (r.base < other.base + other.size && other.base < r.base + r.size) return 0;
        }
        if (slots > SIZE_MAX - 1023) return 0;
        size_t offset = (r.base / PAGE_SIZE) & 1023U;
        slots = ((slots + 1023 - offset) & ~1023UL) + offset;
        if (r.size / PAGE_SIZE > SIZE_MAX - slots) return 0;
        slots += r.size / PAGE_SIZE;
    }
    for (size_t i = 0; i < map->reserved_count; i++) {
        BootRamRange r = map->reserved[i];
        if (!r.size || r.size > UINTPTR_MAX - r.base) return 0;
    }
    return slots;
}

size_t pmm_metadata_size(const BootMemoryMap* map) {
    size_t slots = map_slots(map);
    if (!slots || slots > (SIZE_MAX - PAGE_SIZE + 1) / 10) return 0;
    return (slots * 10 + PAGE_SIZE - 1) & ~(size_t)(PAGE_SIZE - 1);
}

static void reserve_range(uintptr_t base, size_t size) {
    for (size_t i = 0; i < g_bank_count; i++) {
        PmmBank bank = g_banks[i];
        uintptr_t end = base + size, top = bank.base + bank.pages * PAGE_SIZE;
        uintptr_t lo = base > bank.base ? base : bank.base;
        uintptr_t hi = end < top ? end : top;
        if (hi <= lo) continue;
        size_t first = bank.first + (lo - bank.base) / PAGE_SIZE;
        size_t last = bank.first + (hi - bank.base + PAGE_SIZE - 1) / PAGE_SIZE;
        for (size_t idx = first; idx < last; idx++) page_state_map[idx] = PAGE_STATE_RESERVED;
    }
}

int pmm_init_map(const BootMemoryMap* map, uintptr_t metadata, size_t metadata_bytes) {
    return pmm_init_mapped(map, metadata, physical_to_kernel(metadata), metadata_bytes);
}

int pmm_init_mapped(const BootMemoryMap* map, uintptr_t metadata, void* metadata_pointer,
                    size_t metadata_bytes) {
    total_pages = free_pages = g_bank_count = g_physical_pages = reserved_pages = 0;
    page_order_map = page_state_map = NULL;
    pmm_smp_ready = 0;
    spinlock_init(&g_pmm_lock);
    g_pcp_cached_pages = 0;
    for (uint32_t c = 0; c < PMM_PCP_MAX_CPUS; c++) {
        spinlock_init(&g_pcp[c].lock);
        g_pcp[c].count = 0;
    }
    rejected_frees = committed_pages = system_reserve_pages = 0;
    commit_pool_ready = 0;
    for (size_t i = 0; i < BUDDY_NR_ORDERS; i++) free_lists[i] = NULL;
    size_t needed = pmm_metadata_size(map);
    if (!needed || !metadata || !metadata_pointer
        || ((uintptr_t)metadata_pointer & (PAGE_SIZE - 1))
        || (metadata & (PAGE_SIZE - 1)) || metadata_bytes < needed
        || metadata_bytes > UINTPTR_MAX - metadata
        || metadata_bytes > UINTPTR_MAX - (uintptr_t)metadata_pointer) return -1;
    int contained = 0;
    for (size_t i = 0; i < map->bank_count; i++) {
        BootRamRange r = map->banks[i];
        if (metadata >= r.base && metadata - r.base < r.size
            && metadata_bytes <= r.size - (metadata - r.base)) contained = 1;
    }
    if (!contained) return -1;
    for (size_t i = 0; i < map->reserved_count; i++) {
        BootRamRange r = map->reserved[i];
        if (metadata < r.base + r.size && r.base < metadata + metadata_bytes) return -1;
    }
    total_pages = map_slots(map);
    size_t first = 0;
    for (size_t i = 0; i < map->bank_count; i++) {
        size_t offset = (map->banks[i].base / PAGE_SIZE) & 1023U;
        first = ((first + 1023 - offset) & ~1023UL) + offset;
        size_t pages = map->banks[i].size / PAGE_SIZE;
        g_banks[g_bank_count++] = (PmmBank){map->banks[i].base, pages, first};
        first += pages;
        g_physical_pages += pages;
    }
    uintptr_t meta = (uintptr_t)metadata_pointer;
    page_order_map = (uint8_t*)meta; meta += total_pages;
    page_state_map = (uint8_t*)meta; meta += total_pages;
    page_ref_map = (uint16_t*)meta; meta += total_pages * 2;
    page_pin_map = (uint16_t*)meta; meta += total_pages * 2;
    page_cow_credit_map = (uint16_t*)meta; meta += total_pages * 2;
    page_cow_claim_map = (uint8_t*)meta; meta += total_pages;
    page_kind_map = (uint8_t*)meta;
    for (size_t i = 0; i < needed; i++) ((uint8_t*)metadata_pointer)[i] = 0;
    for (size_t i = 0; i < total_pages; i++) page_order_map[i] = ORDER_INVALID;
    // A temporary tail state identifies available slots until lists are built.
    for (size_t i = 0; i < g_bank_count; i++) {
        PmmBank bank = g_banks[i];
        for (size_t j = 0; j < bank.pages; j++) page_state_map[bank.first + j] = PAGE_STATE_FREE_TAIL;
    }
    reserve_range(0, PAGE_SIZE);
    reserve_range(metadata, metadata_bytes);
    for (size_t i = 0; i < map->reserved_count; i++)
        reserve_range(map->reserved[i].base, map->reserved[i].size);
    for (size_t i = 0; i < g_bank_count; i++) {
        PmmBank bank = g_banks[i];
        size_t idx = bank.first, end = idx + bank.pages;
        while (idx < end) {
            if (page_state_map[idx] == PAGE_STATE_RESERVED) { idx++; continue; }
            size_t begin = idx;
            while (idx < end && page_state_map[idx] != PAGE_STATE_RESERVED) idx++;
            buddy_free_range(begin, idx);
            free_pages += idx - begin;
        }
    }
    reserved_pages = total_pages - free_pages;
    LOG_INFO0("PMM: Buddy allocator online.\n");
    LOG_INFO_U("  Total pages: ", g_physical_pages);
    LOG_INFO_U("  Free pages:  ", free_pages);
    return 0;
}

void pmm_init(uintptr_t ram_base, size_t ram_size, uintptr_t kernel_end) {
    BootMemoryMap map = {.banks = {{ram_base, ram_size}}, .bank_count = 1};
    if (kernel_end < ram_base || kernel_end > UINTPTR_MAX - PAGE_SIZE + 1) {
        (void)pmm_init_map(NULL, 0, 0);
        return;
    }
    if (kernel_end > ram_base) {
        map.reserved[0] = (BootRamRange){ram_base, kernel_end - ram_base};
        map.reserved_count = 1;
    }
    uintptr_t meta = (kernel_end + PAGE_SIZE - 1) & ~(uintptr_t)(PAGE_SIZE - 1);
    (void)pmm_init_map(&map, meta, pmm_metadata_size(&map));
}

uintptr_t pmm_alloc_page(void) {
    return pcp_alloc_order0(PMM_ALLOC_KERNEL);
}

uintptr_t pmm_alloc_user_page(void) {
    return pcp_alloc_order0(PMM_ALLOC_USER);
}

uintptr_t pmm_alloc_committed_page(void) {
    return pcp_alloc_order0(PMM_ALLOC_COMMITTED);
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
        && paddr_to_idx(paddr) != SIZE_MAX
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
    if (paddr_to_idx(paddr) == SIZE_MAX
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
    if (result == 0) {
        if (page_ref_map[idx] == 0 || page_cow_credit_map[idx] != 0
            || page_cow_claim_map[idx] != 0) {
            result = -1;
        } else {
            page_ref_map[idx]--;
            if (page_ref_map[idx] == 0 && page_pin_map[idx] == 0) {
                result = pcp_or_buddy_free_locked(paddr);
                spinlock_release(&g_pmm_lock);
                spinlock_irq_restore(flags);
                return result;
            }
        }
    }
    if (result < 0) rejected_frees++;
    spinlock_release(&g_pmm_lock);
    spinlock_irq_restore(flags);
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
    if (result == 0 && free_now) {
        result = pcp_or_buddy_free_locked(paddr);
    } else if (result < 0) {
        rejected_frees++;
    }
    spinlock_release(&g_pmm_lock);
    spinlock_irq_restore(flags);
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
        if (free_now) (void)pcp_or_buddy_free_locked(paddr);
    } else {
        rejected_frees++;
    }
    spinlock_release(&g_pmm_lock);
    spinlock_irq_restore(flags);
}

void pmm_cow_claim_abort(uintptr_t paddr) {
    uint64_t flags = spinlock_acquire_irqsave(&g_pmm_lock);
    size_t idx;
    int valid = frame_index_locked(paddr, &idx) == 0
        && page_cow_claim_map[idx] != 0 && page_ref_map[idx] > 0;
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
        if (page_ref_map[idx] == 0 && page_pin_map[idx] == 0) {
            (void)pcp_or_buddy_free_locked(paddr);
        }
    } else {
        rejected_frees++;
    }
    spinlock_release(&g_pmm_lock);
    spinlock_irq_restore(flags);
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
    if (result == 0) {
        if (page_pin_map[idx] == 0) result = -1;
        else {
            page_pin_map[idx]--;
            if (page_pin_map[idx] == 0 && page_ref_map[idx] == 0) {
                result = pcp_or_buddy_free_locked(paddr);
            }
        }
    }
    spinlock_release(&g_pmm_lock);
    spinlock_irq_restore(flags);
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
    if (__atomic_load_n(&g_pcp_cached_pages, __ATOMIC_RELAXED) > 0) {
        pmm_pcp_drain_all_locked();
    }
    if (!page_order_map || !page_state_map || reserved_pages > total_pages
        || free_pages > total_pages - reserved_pages) {
        return -1;
    }

    size_t idx = 0, scanned_free = 0, scanned_reserved = 0;
    while (idx < total_pages) {
        PageState state = (PageState)page_state_map[idx];
        if (state == PAGE_STATE_RESERVED) {
            if (page_order_map[idx] != ORDER_INVALID || page_ref_map[idx] || page_pin_map[idx]
                || page_cow_credit_map[idx] || page_cow_claim_map[idx] || page_kind_map[idx]) return -1;
            scanned_reserved++;
            idx++;
            continue;
        }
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

        if (state == PAGE_STATE_FREE_HEAD) scanned_free += block_size(order);
        if (state == PAGE_STATE_FREE_HEAD && order < BUDDY_MAX_ORDER) {
            size_t buddy = idx ^ block_size(order);
            if (block_in_bank(idx < buddy ? idx : buddy, block_size(order + 1))
                && buddy < total_pages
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
        BuddyNode* prev = NULL;
        size_t visited = 0;
        while (node) {
            if (visited++ >= total_pages) return -1;
            if (node->magic != BUDDY_FREE_MAGIC || node->prev != prev) return -1;
            uintptr_t paddr = kernel_to_physical(node);
            if (paddr_to_idx(paddr) == SIZE_MAX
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
            prev = node;
            node = node->next;
        }
    }
    return listed_free_pages == free_pages && scanned_free == free_pages
        && scanned_reserved == reserved_pages ? 0 : -1;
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
    size_t result = free_pages
        + __atomic_load_n(&g_pcp_cached_pages, __ATOMIC_RELAXED);
    if (need_lock) { spinlock_release(&g_pmm_lock); spinlock_irq_restore(flags); }
    return result;
}

size_t pmm_total_count(void) {
    return g_physical_pages;
}

size_t pmm_rejected_free_count(void) {
    int need_lock = pmm_smp_ready;
    uint64_t flags = 0;
    if (need_lock) flags = spinlock_acquire_irqsave(&g_pmm_lock);
    size_t result = rejected_frees;
    if (need_lock) { spinlock_release(&g_pmm_lock); spinlock_irq_restore(flags); }
    return result;
}
