//
// Buddy-system physical page frame allocator.
// Manages all physical RAM, supporting single-page and contiguous multi-page
// allocations. Orders 0..10 allow up to 2^10 = 1024 pages (4 MB) contiguous.
//
// Free list nodes are embedded in the free pages themselves (BuddyNode).
// Per-page packed 64-bit metadata enables single-cacheline atomic refcount,
// pin, kind, and lockless per-CPU order-0 magazine (PCP) alloc/free paths.
//

#include "pmm.h"
#include "physical_access.h"
#include "debug.h"
#include "spinlock.h"
#ifndef NEVA_HOST_TEST
#include "cpulocal.h"
#endif
#include <stdint.h>
#include <stddef.h>

#define BUDDY_NR_ORDERS  (BUDDY_MAX_ORDER + 1)
#define ORDER_INVALID    0xFU
#define PMM_PCP_MAX_CPUS 8U
#define PMM_PCP_CAPACITY 64U
#define PMM_PCP_BATCH    32U

typedef enum {
    PAGE_STATE_RESERVED = 0,
    PAGE_STATE_FREE_HEAD,
    PAGE_STATE_FREE_TAIL,
    PAGE_STATE_ALLOCATED_HEAD,
    PAGE_STATE_ALLOCATED_TAIL,
    PAGE_STATE_PCP,
    PAGE_STATE_FREEING,
} PageState;

// Packed 64-bit per-page metadata layout:
//   bits  0..15 : refcount   (uint16_t)
//   bits 16..31 : pincount   (uint16_t)
//   bits 32..47 : cow_credit (uint16_t)
//   bits 48..51 : PageState  (4 bits)
//   bits 52..55 : order      (4 bits: 0..10 or ORDER_INVALID=0xF)
//   bits 56..59 : frame kind (4 bits: PmmFrameKind)
//   bit  60     : cow_claim  (1 bit)
#define PMM_META_REF_SHIFT    0U
#define PMM_META_PIN_SHIFT    16U
#define PMM_META_CREDIT_SHIFT 32U
#define PMM_META_STATE_SHIFT  48U
#define PMM_META_ORDER_SHIFT  52U
#define PMM_META_KIND_SHIFT   56U
#define PMM_META_CLAIM_SHIFT  60U

#define PMM_META_U16_MASK   0xFFFFULL
#define PMM_META_U4_MASK    0xFULL
#define PMM_META_U1_MASK    0x1ULL
#define PMM_META_REF_ONE    (1ULL << PMM_META_REF_SHIFT)
#define PMM_META_PIN_ONE    (1ULL << PMM_META_PIN_SHIFT)
#define PMM_META_CREDIT_ONE (1ULL << PMM_META_CREDIT_SHIFT)
#define PMM_META_CLAIM_BIT  (1ULL << PMM_META_CLAIM_SHIFT)
#define PMM_META_KIND_MASK  (PMM_META_U4_MASK << PMM_META_KIND_SHIFT)

static inline uint64_t pmm_meta_pack(uint16_t ref, uint16_t pin,
                                     uint16_t credit, PageState state,
                                     uint32_t order, PmmFrameKind kind,
                                     uint32_t claim) {
    return ((uint64_t)ref << PMM_META_REF_SHIFT)
        | ((uint64_t)pin << PMM_META_PIN_SHIFT)
        | ((uint64_t)credit << PMM_META_CREDIT_SHIFT)
        | (((uint64_t)state & PMM_META_U4_MASK) << PMM_META_STATE_SHIFT)
        | (((uint64_t)order & PMM_META_U4_MASK) << PMM_META_ORDER_SHIFT)
        | (((uint64_t)kind & PMM_META_U4_MASK) << PMM_META_KIND_SHIFT)
        | (((uint64_t)claim & PMM_META_U1_MASK) << PMM_META_CLAIM_SHIFT);
}

static inline uint16_t pmm_meta_ref(uint64_t w) {
    return (uint16_t)((w >> PMM_META_REF_SHIFT) & PMM_META_U16_MASK);
}

static inline uint16_t pmm_meta_pin(uint64_t w) {
    return (uint16_t)((w >> PMM_META_PIN_SHIFT) & PMM_META_U16_MASK);
}

static inline uint16_t pmm_meta_credit(uint64_t w) {
    return (uint16_t)((w >> PMM_META_CREDIT_SHIFT) & PMM_META_U16_MASK);
}

static inline PageState pmm_meta_state(uint64_t w) {
    return (PageState)((w >> PMM_META_STATE_SHIFT) & PMM_META_U4_MASK);
}

static inline uint32_t pmm_meta_order(uint64_t w) {
    return (uint32_t)((w >> PMM_META_ORDER_SHIFT) & PMM_META_U4_MASK);
}

static inline PmmFrameKind pmm_meta_kind(uint64_t w) {
    return (PmmFrameKind)((w >> PMM_META_KIND_SHIFT) & PMM_META_U4_MASK);
}

static inline uint32_t pmm_meta_claim(uint64_t w) {
    return (uint32_t)((w >> PMM_META_CLAIM_SHIFT) & PMM_META_U1_MASK);
}

#define BUDDY_FREE_MAGIC 0x4E45564146524545ULL

// Embedded free list node — stored at offset 0 of a free page
typedef struct BuddyNode {
    struct BuddyNode* prev;
    struct BuddyNode* next;
    uint64_t magic;
} BuddyNode;

// Packed indices preserve physical PFN alignment; merge checks enforce bank boundaries.
typedef struct {
    uintptr_t base;
    size_t pages;
    size_t first;
} PmmBank;

// Read-mostly configuration isolated on its own cache lines so hot lock and
// counter mutations never invalidate physical-bank translation metadata.
typedef struct {
    _Alignas(64) uint64_t* page_meta;
    uintptr_t bank0_base;
    size_t bank0_pages;
    size_t bank0_first;
    size_t bank_count;
    size_t physical_pages;
    size_t total_pages;
    size_t reserved_pages;
    size_t system_reserve_pages;
    int smp_ready;
    int commit_pool_ready;
    PmmBank banks[BOOT_RAM_BANKS];
} PmmReadMostly;

typedef struct {
    _Alignas(64) SpinLock lock;
} PmmAlignedLock;

typedef struct {
    _Alignas(64) BuddyNode* free_lists[BUDDY_NR_ORDERS];
    size_t free_pages;
    size_t committed_pages;
} PmmBuddyState;

typedef struct {
    _Alignas(64) uint32_t low_headroom;
} PmmHeadroomFlag;

typedef struct {
    _Alignas(64) size_t rejected_frees;
} PmmRejectedStats;

// Per-CPU order-0 page magazines (PCP) to eliminate g_pmm_lock contention on
// hot single-page allocation and free paths. Lock hierarchy: g_pmm_lock -> pcp.lock.
typedef struct {
    _Alignas(64) SpinLock lock;
    uint32_t count;
    uintptr_t pages[PMM_PCP_CAPACITY];
} PmmPcpCache;

_Static_assert((sizeof(PmmReadMostly) % 64U) == 0U, "PmmReadMostly must be cacheline-sized");
_Static_assert(sizeof(PmmAlignedLock) == 64U, "PmmAlignedLock must occupy a full cacheline");
_Static_assert((sizeof(PmmBuddyState) % 64U) == 0U, "PmmBuddyState must be cacheline-sized");
_Static_assert(sizeof(PmmHeadroomFlag) == 64U, "PmmHeadroomFlag must occupy a full cacheline");
_Static_assert(sizeof(PmmRejectedStats) == 64U, "PmmRejectedStats must occupy a full cacheline");
_Static_assert((sizeof(PmmPcpCache) % 64U) == 0U, "PmmPcpCache must be cacheline-sized");

static PmmReadMostly g_pmm_ro;
static PmmAlignedLock g_pmm_lock_line;
static PmmBuddyState g_pmm_buddy;
static PmmHeadroomFlag g_pmm_headroom;
static PmmRejectedStats g_pmm_rejected;
static PmmPcpCache g_pcp[PMM_PCP_MAX_CPUS];

#define g_pmm_lock (g_pmm_lock_line.lock)

static inline uint32_t pmm_current_cpu_index(void) {
#ifdef NEVA_HOST_TEST
    return 0U;
#else
    CpuLocal* cl = cpulocal_get();
    if (!cl) return 0U;
    uint32_t id = cl->cpu_id;
    return id < PMM_PCP_MAX_CPUS ? id : (id % PMM_PCP_MAX_CPUS);
#endif
}

static inline uint64_t pmm_meta_load(size_t idx) {
    return __atomic_load_n(&g_pmm_ro.page_meta[idx], __ATOMIC_ACQUIRE);
}

static inline void pmm_meta_store(size_t idx, uint64_t val) {
    __atomic_store_n(&g_pmm_ro.page_meta[idx], val, __ATOMIC_RELEASE);
}

static inline int pmm_meta_cas(size_t idx, uint64_t* expected, uint64_t desired) {
#if defined(NEVA_ARCH_MIPS32) || (defined(UINTPTR_MAX) && UINTPTR_MAX == 0xFFFFFFFFUL)
    int need_lock = g_pmm_ro.smp_ready;
    uint64_t flags = 0;
    if (need_lock) flags = spinlock_acquire_irqsave(&g_pmm_lock);
    uint64_t cur = g_pmm_ro.page_meta[idx];
    int ok = (cur == *expected);
    if (ok) {
        g_pmm_ro.page_meta[idx] = desired;
    } else {
        *expected = cur;
    }
    if (need_lock) {
        spinlock_release(&g_pmm_lock);
        spinlock_irq_restore(flags);
    }
    return ok;
#else
    return __atomic_compare_exchange_n(&g_pmm_ro.page_meta[idx], expected, desired,
                                       0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
#endif
}

static inline int pmm_meta_cas_under_pmm_lock(size_t idx, uint64_t* expected,
                                              uint64_t desired) {
#if defined(NEVA_ARCH_MIPS32) || (defined(UINTPTR_MAX) && UINTPTR_MAX == 0xFFFFFFFFUL)
    uint64_t cur = g_pmm_ro.page_meta[idx];
    if (cur == *expected) {
        g_pmm_ro.page_meta[idx] = desired;
        return 1;
    }
    *expected = cur;
    return 0;
#else
    return __atomic_compare_exchange_n(&g_pmm_ro.page_meta[idx], expected, desired,
                                       0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
#endif
}

static inline size_t pmm_pcp_cached_total(void) {
    size_t total = 0;
    for (uint32_t c = 0; c < PMM_PCP_MAX_CPUS; c++) {
        total += __atomic_load_n(&g_pcp[c].count, __ATOMIC_RELAXED);
    }
    return total;
}

static inline void pmm_record_rejected_free(void) {
    __atomic_fetch_add(&g_pmm_rejected.rejected_frees, 1U, __ATOMIC_RELAXED);
}

static void pmm_pcp_drain_all_locked(void);

static inline int pmm_below_user_headroom_locked(size_t extra_requested) {
    if (!g_pmm_ro.commit_pool_ready) return 0;
    if (g_pmm_buddy.committed_pages > SIZE_MAX - g_pmm_ro.system_reserve_pages) {
        return 1;
    }
    size_t floor_pages = g_pmm_buddy.committed_pages + g_pmm_ro.system_reserve_pages;
    if (g_pmm_buddy.free_pages < extra_requested) return 1;
    return (g_pmm_buddy.free_pages - extra_requested) < floor_pages;
}

static inline void pmm_refresh_low_headroom_locked(void) {
    uint32_t low = 0U;
    if (g_pmm_ro.commit_pool_ready) {
        if (g_pmm_buddy.committed_pages > SIZE_MAX - g_pmm_ro.system_reserve_pages) {
            low = 1U;
        } else {
            size_t floor_pages = g_pmm_buddy.committed_pages
                + g_pmm_ro.system_reserve_pages;
            low = (g_pmm_buddy.free_pages <= floor_pages) ? 1U : 0U;
        }
    }
    __atomic_store_n(&g_pmm_headroom.low_headroom, low, __ATOMIC_RELEASE);
}

void pmm_enable_smp(void) {
    __atomic_store_n(&g_pmm_ro.smp_ready, 1, __ATOMIC_RELEASE);
}

int pmm_commit_pool_init(size_t reserve_pages) {
    int need_lock = g_pmm_ro.smp_ready;
    uint64_t flags = 0;
    if (need_lock) flags = spinlock_acquire_irqsave(&g_pmm_lock);
    int result = -1;
    if (!g_pmm_ro.commit_pool_ready && reserve_pages > 0
        && reserve_pages < g_pmm_buddy.free_pages) {
        g_pmm_ro.system_reserve_pages = reserve_pages;
        g_pmm_buddy.committed_pages = 0;
        g_pmm_ro.commit_pool_ready = 1;
        pmm_refresh_low_headroom_locked();
        if (__atomic_load_n(&g_pmm_headroom.low_headroom, __ATOMIC_RELAXED)) {
            pmm_pcp_drain_all_locked();
            pmm_refresh_low_headroom_locked();
        }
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
    int need_lock = g_pmm_ro.smp_ready;
    uint64_t flags = 0;
    if (need_lock) flags = spinlock_acquire_irqsave(&g_pmm_lock);
    int result = -1;
    if (g_pmm_ro.commit_pool_ready
        && page_count <= SIZE_MAX - g_pmm_buddy.committed_pages) {
        int drained = 0;
        if (g_pmm_ro.system_reserve_pages > g_pmm_buddy.free_pages
            || g_pmm_buddy.committed_pages
                > g_pmm_buddy.free_pages - g_pmm_ro.system_reserve_pages
            || page_count
                > g_pmm_buddy.free_pages - g_pmm_ro.system_reserve_pages
                      - g_pmm_buddy.committed_pages) {
            pmm_pcp_drain_all_locked();
            drained = 1;
        }
        if (g_pmm_ro.system_reserve_pages <= g_pmm_buddy.free_pages
            && g_pmm_buddy.committed_pages
                <= g_pmm_buddy.free_pages - g_pmm_ro.system_reserve_pages
            && page_count
                <= g_pmm_buddy.free_pages - g_pmm_ro.system_reserve_pages
                       - g_pmm_buddy.committed_pages) {
            g_pmm_buddy.committed_pages += page_count;
            pmm_refresh_low_headroom_locked();
            if (__atomic_load_n(&g_pmm_headroom.low_headroom, __ATOMIC_RELAXED)
                && !drained) {
                pmm_pcp_drain_all_locked();
                pmm_refresh_low_headroom_locked();
            }
            result = 0;
        } else if (drained) {
            pmm_refresh_low_headroom_locked();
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
    int need_lock = g_pmm_ro.smp_ready;
    uint64_t flags = 0;
    if (need_lock) flags = spinlock_acquire_irqsave(&g_pmm_lock);
    if (g_pmm_ro.commit_pool_ready && page_count <= g_pmm_buddy.committed_pages) {
        g_pmm_buddy.committed_pages -= page_count;
        pmm_refresh_low_headroom_locked();
    } else {
        pmm_record_rejected_free();
    }
    if (need_lock) {
        spinlock_release(&g_pmm_lock);
        spinlock_irq_restore(flags);
    }
}

void pmm_commit_restore(size_t page_count) {
    if (page_count == 0) return;
    int need_lock = g_pmm_ro.smp_ready;
    uint64_t flags = 0;
    if (need_lock) flags = spinlock_acquire_irqsave(&g_pmm_lock);
    if (g_pmm_ro.commit_pool_ready
        && page_count <= SIZE_MAX - g_pmm_buddy.committed_pages) {
        // The caller still owns the resident frame. Restoring its promise
        // before releasing that frame therefore cannot overcommit memory.
        g_pmm_buddy.committed_pages += page_count;
        pmm_refresh_low_headroom_locked();
        if (__atomic_load_n(&g_pmm_headroom.low_headroom, __ATOMIC_RELAXED)) {
            pmm_pcp_drain_all_locked();
            pmm_refresh_low_headroom_locked();
        }
    } else {
        pmm_record_rejected_free();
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
    int need_lock = g_pmm_ro.smp_ready;
    uint64_t flags = 0;
    if (need_lock) flags = spinlock_acquire_irqsave(&g_pmm_lock);
    size_t count = g_pmm_buddy.committed_pages;
    if (need_lock) {
        spinlock_release(&g_pmm_lock);
        spinlock_irq_restore(flags);
    }
    return count;
}

size_t pmm_system_reserve_count(void) {
    return g_pmm_ro.system_reserve_pages;
}

// ============================================================================
// Helpers
// ============================================================================

static inline size_t paddr_to_idx(uintptr_t paddr) {
    if (__builtin_expect((paddr & (PAGE_SIZE - 1U)) != 0U, 0)) return SIZE_MAX;
    if (__builtin_expect(g_pmm_ro.bank_count == 1U, 1)) {
        if (__builtin_expect(paddr >= g_pmm_ro.bank0_base, 1)) {
            size_t rel = (size_t)((paddr - g_pmm_ro.bank0_base) >> PAGE_SHIFT);
            if (__builtin_expect(rel < g_pmm_ro.bank0_pages, 1)) {
                return g_pmm_ro.bank0_first + rel;
            }
        }
        return SIZE_MAX;
    }
    for (size_t i = 0; i < g_pmm_ro.bank_count; i++) {
        PmmBank bank = g_pmm_ro.banks[i];
        if (paddr >= bank.base
            && ((size_t)((paddr - bank.base) >> PAGE_SHIFT)) < bank.pages) {
            return bank.first + (size_t)((paddr - bank.base) >> PAGE_SHIFT);
        }
    }
    return SIZE_MAX;
}

static inline uintptr_t idx_to_paddr(size_t idx) {
    if (__builtin_expect(g_pmm_ro.bank_count == 1U, 1)) {
        if (__builtin_expect(idx >= g_pmm_ro.bank0_first
                             && idx - g_pmm_ro.bank0_first < g_pmm_ro.bank0_pages, 1)) {
            return g_pmm_ro.bank0_base
                + ((uintptr_t)(idx - g_pmm_ro.bank0_first) << PAGE_SHIFT);
        }
        return 0;
    }
    for (size_t i = 0; i < g_pmm_ro.bank_count; i++) {
        PmmBank bank = g_pmm_ro.banks[i];
        if (idx >= bank.first && idx - bank.first < bank.pages) {
            return bank.base + ((uintptr_t)(idx - bank.first) << PAGE_SHIFT);
        }
    }
    return 0;
}

static inline int block_in_bank(size_t idx, size_t pages) {
    if (__builtin_expect(g_pmm_ro.bank_count == 1U, 1)) {
        return idx >= g_pmm_ro.bank0_first
            && idx - g_pmm_ro.bank0_first < g_pmm_ro.bank0_pages
            && pages <= g_pmm_ro.bank0_pages - (idx - g_pmm_ro.bank0_first);
    }
    for (size_t i = 0; i < g_pmm_ro.bank_count; i++) {
        PmmBank bank = g_pmm_ro.banks[i];
        if (idx >= bank.first && idx - bank.first < bank.pages) {
            return pages <= bank.pages - (idx - bank.first);
        }
    }
    return 0;
}

static inline size_t block_size(int order) {
    return (size_t)1 << order;
}

static void mark_block_free_full(size_t idx, int order) {
    uint64_t head_val = pmm_meta_pack(0, 0, 0, PAGE_STATE_FREE_HEAD,
                                      (uint32_t)order, PMM_FRAME_FREE, 0);
    uint64_t tail_val = pmm_meta_pack(0, 0, 0, PAGE_STATE_FREE_TAIL,
                                      ORDER_INVALID, PMM_FRAME_FREE, 0);
    pmm_meta_store(idx, head_val);
    size_t pages = block_size(order);
    for (size_t i = 1; i < pages; i++) {
        pmm_meta_store(idx + i, tail_val);
    }
}

static int block_metadata_matches_full(size_t idx, int order,
                                       PageState head, PageState tail) {
    size_t pages = block_size(order);
    if (idx >= g_pmm_ro.total_pages || pages > g_pmm_ro.total_pages - idx
        || !block_in_bank(idx, pages) || (idx & (pages - 1U)) != 0U) {
        return 0;
    }
    uint64_t hw = pmm_meta_load(idx);
    if (pmm_meta_order(hw) != (uint32_t)order || pmm_meta_state(hw) != head) {
        return 0;
    }
    for (size_t i = 1; i < pages; i++) {
        uint64_t tw = pmm_meta_load(idx + i);
        if (pmm_meta_order(tw) != ORDER_INVALID || pmm_meta_state(tw) != tail) {
            return 0;
        }
    }
    return 1;
}

static inline int block_metadata_matches(size_t idx, int order,
                                         PageState head, PageState tail) {
#ifdef NEVA_PMM_DEBUG
    return block_metadata_matches_full(idx, order, head, tail);
#else
    (void)tail;
    size_t pages = block_size(order);
    if (idx >= g_pmm_ro.total_pages || pages > g_pmm_ro.total_pages - idx
        || !block_in_bank(idx, pages) || (idx & (pages - 1U)) != 0U) {
        return 0;
    }
    uint64_t hw = pmm_meta_load(idx);
    return pmm_meta_order(hw) == (uint32_t)order && pmm_meta_state(hw) == head;
#endif
}

// ============================================================================
// Free list operations
// ============================================================================

static inline void free_list_push(int order, size_t idx) {
    BuddyNode* node = physical_to_kernel(idx_to_paddr(idx));
    BuddyNode* head = g_pmm_buddy.free_lists[order];
    node->prev = NULL;
    node->next = head;
    node->magic = BUDDY_FREE_MAGIC;
    if (head) head->prev = node;
    g_pmm_buddy.free_lists[order] = node;
}

static inline size_t free_list_pop(int order) {
    BuddyNode* node = g_pmm_buddy.free_lists[order];
    if (!node) return SIZE_MAX;
    BuddyNode* next = node->next;
    if (next) next->prev = NULL;
    g_pmm_buddy.free_lists[order] = next;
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
        if (g_pmm_buddy.free_lists[order] != target) return -1;
        g_pmm_buddy.free_lists[order] = target->next;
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
        if (g_pmm_buddy.free_lists[order] != target) return 0;
    } else if (target->prev->next != target) {
        return 0;
    }
    if (target->next != NULL && target->next->prev != target) return 0;
    return 1;
}

// ============================================================================
// Core allocation & free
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
        if (g_pmm_ro.commit_pool_ready) {
            size_t protected_pages = g_pmm_buddy.committed_pages;
            if (allocation_class == PMM_ALLOC_USER) {
                if (protected_pages > SIZE_MAX - g_pmm_ro.system_reserve_pages) {
                    return 0;
                }
                protected_pages += g_pmm_ro.system_reserve_pages;
            } else if (allocation_class == PMM_ALLOC_COMMITTED) {
                if (g_pmm_buddy.committed_pages < requested_pages) return 0;
                protected_pages = g_pmm_buddy.committed_pages - requested_pages;
            }
            if (g_pmm_buddy.free_pages < requested_pages
                || g_pmm_buddy.free_pages - requested_pages < protected_pages) {
                headroom_ok = 0;
            }
        }

        int avail = order;
        if (headroom_ok) {
            while (avail < BUDDY_NR_ORDERS && g_pmm_buddy.free_lists[avail] == NULL) {
                avail++;
            }
        }
        if (!headroom_ok || avail >= BUDDY_NR_ORDERS) {
            if (attempt == 0 && pmm_pcp_cached_total() > 0) {
                pmm_pcp_drain_all_locked();
                continue;
            }
            pmm_refresh_low_headroom_locked();
            return 0;
        }

        // Preserve the Wave-2 no-overcommit invariant: whenever buddy
        // free_pages would drop to or below committed_pages + system_reserve,
        // disable PCP push and drain all magazines so lockless user pops can
        // never consume reserved or committed frames.
        if (g_pmm_ro.commit_pool_ready && allocation_class != PMM_ALLOC_USER) {
            size_t floor_pages = (g_pmm_buddy.committed_pages
                                  > SIZE_MAX - g_pmm_ro.system_reserve_pages)
                ? SIZE_MAX
                : (g_pmm_buddy.committed_pages + g_pmm_ro.system_reserve_pages);
            if ((g_pmm_buddy.free_pages < requested_pages
                 || g_pmm_buddy.free_pages - requested_pages <= floor_pages)
                && (__atomic_load_n(&g_pmm_headroom.low_headroom, __ATOMIC_RELAXED) == 0U
                    || pmm_pcp_cached_total() > 0)) {
                pmm_pcp_drain_all_locked();
                avail = order;
                while (avail < BUDDY_NR_ORDERS
                       && g_pmm_buddy.free_lists[avail] == NULL) {
                    avail++;
                }
                if (avail >= BUDDY_NR_ORDERS) {
                    pmm_refresh_low_headroom_locked();
                    return 0;
                }
            }
        }

        size_t block = paddr_to_idx(kernel_to_physical(g_pmm_buddy.free_lists[avail]));
        if (!block_metadata_matches(block, avail, PAGE_STATE_FREE_HEAD,
                                    PAGE_STATE_FREE_TAIL)
            || g_pmm_buddy.free_pages < requested_pages) {
            return 0;
        }
        (void)free_list_pop(avail);

        // Split down to requested order in O(avail - order): interior pages of
        // a free block already carry (ORDER_INVALID, PAGE_STATE_FREE_TAIL), so
        // only the newly created buddy head needs updating at each split level.
        while (avail > order) {
            avail--;
            size_t buddy = block ^ block_size(avail);
            pmm_meta_store(buddy, pmm_meta_pack(0, 0, 0, PAGE_STATE_FREE_HEAD,
                                                (uint32_t)avail, PMM_FRAME_FREE, 0));
            free_list_push(avail, buddy);
        }

        pmm_meta_store(block, pmm_meta_pack(1, 0, 0, PAGE_STATE_ALLOCATED_HEAD,
                                            (uint32_t)order, PMM_FRAME_PRIVATE, 0));
        if (order > 0) {
            uint64_t tail_val = pmm_meta_pack(1, 0, 0, PAGE_STATE_ALLOCATED_TAIL,
                                              ORDER_INVALID, PMM_FRAME_PRIVATE, 0);
            for (size_t i = 1; i < requested_pages; i++) {
                pmm_meta_store(block + i, tail_val);
            }
        }
        g_pmm_buddy.free_pages -= requested_pages;
        pmm_refresh_low_headroom_locked();
        return idx_to_paddr(block);
    }
    return 0;
}

static uintptr_t buddy_alloc(int order, PmmAllocationClass allocation_class) {
    int need_lock = g_pmm_ro.smp_ready;
    uint64_t flags = 0;
    if (need_lock) flags = spinlock_acquire_irqsave(&g_pmm_lock);
    uintptr_t paddr = buddy_alloc_locked(order, allocation_class);
    if (need_lock) {
        spinlock_release(&g_pmm_lock);
        spinlock_irq_restore(flags);
    }
    return paddr;
}

// Merge and release a pre-validated block whose pages are exclusively owned
// by the caller (ref/pin/credit/claim == 0). Runs in O(order) for order-0.
static int buddy_free_verified_locked(size_t idx, int order) {
    size_t merged_idx = idx;
    int merged_order = order;
    while (merged_order < BUDDY_MAX_ORDER) {
        size_t buddy = merged_idx ^ block_size(merged_order);
        size_t pair_lo = merged_idx < buddy ? merged_idx : buddy;
        if (!block_in_bank(pair_lo, block_size(merged_order + 1))
            || buddy >= g_pmm_ro.total_pages) {
            break;
        }
        uint64_t bw = pmm_meta_load(buddy);
        if (pmm_meta_state(bw) != PAGE_STATE_FREE_HEAD
            || pmm_meta_order(bw) != (uint32_t)merged_order) {
            break;
        }
        if (!block_metadata_matches(buddy, merged_order, PAGE_STATE_FREE_HEAD,
                                    PAGE_STATE_FREE_TAIL)
            || !free_list_contains(merged_order, buddy)) {
            pmm_record_rejected_free();
            return -1;
        }
        merged_idx &= ~block_size(merged_order);
        merged_order++;
    }

    uint64_t free_tail = pmm_meta_pack(0, 0, 0, PAGE_STATE_FREE_TAIL,
                                       ORDER_INVALID, PMM_FRAME_FREE, 0);
    size_t current_idx = idx;
    for (int current_order = order; current_order < merged_order; current_order++) {
        size_t buddy = current_idx ^ block_size(current_order);
        (void)free_list_remove(current_order, buddy);
        // Demote the absorbed buddy head to tail; its interior pages are
        // already PAGE_STATE_FREE_TAIL.
        pmm_meta_store(buddy, free_tail);
        current_idx &= ~block_size(current_order);
    }

    // Clear the newly freed block's metadata to FREE_TAIL, then stamp the final
    // merged head as FREE_HEAD.
    size_t freed_pages = block_size(order);
    for (size_t i = 0; i < freed_pages; i++) {
        pmm_meta_store(idx + i, free_tail);
    }
    pmm_meta_store(merged_idx, pmm_meta_pack(0, 0, 0, PAGE_STATE_FREE_HEAD,
                                             (uint32_t)merged_order,
                                             PMM_FRAME_FREE, 0));
    free_list_push(merged_order, merged_idx);
    g_pmm_buddy.free_pages += freed_pages;
    return 0;
}

static void pmm_pcp_drain_all_locked(void) {
    // Prevent concurrent lockless PCP pushes while draining every CPU magazine.
    __atomic_store_n(&g_pmm_headroom.low_headroom, 1U, __ATOMIC_RELEASE);
    for (uint32_t cpu = 0; cpu < PMM_PCP_MAX_CPUS; cpu++) {
        PmmPcpCache* pcp = &g_pcp[cpu];
        uintptr_t drained[PMM_PCP_CAPACITY];
        uint32_t count = 0;
        spinlock_acquire(&pcp->lock);
        count = pcp->count;
        for (uint32_t i = 0; i < count; i++) {
            drained[i] = pcp->pages[i];
        }
        __atomic_store_n(&pcp->count, 0U, __ATOMIC_RELEASE);
        spinlock_release(&pcp->lock);

        for (uint32_t i = 0; i < count; i++) {
            size_t idx = paddr_to_idx(drained[i]);
            if (idx != SIZE_MAX) {
                (void)buddy_free_verified_locked(idx, 0);
            }
        }
    }
}

// Cold PCP overflow / low-headroom free helper outlined so the hot release
// path stays tiny and stack-canary-free.
static __attribute__((noinline)) int pcp_free_slow_locked_or_buddy(uintptr_t paddr,
                                                                   size_t idx) {
    int need_lock = g_pmm_ro.smp_ready;
    uint64_t flags = 0;
    if (need_lock) flags = spinlock_acquire_irqsave(&g_pmm_lock);

    if (!g_pmm_ro.smp_ready
        || __atomic_load_n(&g_pmm_headroom.low_headroom, __ATOMIC_ACQUIRE) != 0U) {
        int res = buddy_free_verified_locked(idx, 0);
        pmm_refresh_low_headroom_locked();
        if (need_lock) {
            spinlock_release(&g_pmm_lock);
            spinlock_irq_restore(flags);
        }
        return res;
    }

    uint32_t cpu = pmm_current_cpu_index();
    PmmPcpCache* pcp = &g_pcp[cpu];
    uintptr_t drained[PMM_PCP_BATCH];
    uint32_t drain_count = 0;

    spinlock_acquire(&pcp->lock);
    uint32_t cnt = pcp->count;
    if (cnt >= PMM_PCP_CAPACITY) {
        for (uint32_t i = 0; i < PMM_PCP_BATCH; i++) {
            drained[i] = pcp->pages[--cnt];
        }
        drain_count = PMM_PCP_BATCH;
    }
    pmm_meta_store(idx, pmm_meta_pack(0, 0, 0, PAGE_STATE_PCP, 0, PMM_FRAME_FREE, 0));
    pcp->pages[cnt++] = paddr;
    __atomic_store_n(&pcp->count, cnt, __ATOMIC_RELEASE);
    spinlock_release(&pcp->lock);

    for (uint32_t i = 0; i < drain_count; i++) {
        size_t d_idx = paddr_to_idx(drained[i]);
        if (d_idx != SIZE_MAX) {
            (void)buddy_free_verified_locked(d_idx, 0);
        }
    }
    pmm_refresh_low_headroom_locked();

    if (need_lock) {
        spinlock_release(&g_pmm_lock);
        spinlock_irq_restore(flags);
    }
    return 0;
}

// Fast-path order-0 free for a frame already exclusively transitioned to
// PAGE_STATE_FREEING (ref=0, pin=0, credit=0, claim=0). Avoids g_pmm_lock
// whenever SMP is active, headroom allows PCP caching, and local PCP has space.
static inline int pcp_free_order0(uintptr_t paddr, size_t idx) {
    if (__builtin_expect(
            g_pmm_ro.smp_ready
            && __atomic_load_n(&g_pmm_headroom.low_headroom, __ATOMIC_ACQUIRE) == 0U,
            1)) {
        uint32_t cpu = pmm_current_cpu_index();
        PmmPcpCache* pcp = &g_pcp[cpu];
        uint64_t pcp_flags = spinlock_acquire_irqsave(&pcp->lock);
        uint32_t cnt = pcp->count;
        if (__builtin_expect(
                __atomic_load_n(&g_pmm_headroom.low_headroom, __ATOMIC_ACQUIRE) == 0U
                && cnt < PMM_PCP_CAPACITY,
                1)) {
            pmm_meta_store(idx, pmm_meta_pack(0, 0, 0, PAGE_STATE_PCP, 0,
                                              PMM_FRAME_FREE, 0));
            pcp->pages[cnt++] = paddr;
            __atomic_store_n(&pcp->count, cnt, __ATOMIC_RELEASE);
            spinlock_release(&pcp->lock);
            spinlock_irq_restore(pcp_flags);
            return 0;
        }
        spinlock_release(&pcp->lock);
        spinlock_irq_restore(pcp_flags);
    }
    return pcp_free_slow_locked_or_buddy(paddr, idx);
}

// Free a frame while caller already holds g_pmm_lock (COW / mapping slow paths).
static int pcp_or_buddy_free_under_pmm_lock(uintptr_t paddr, size_t idx) {
    if (!g_pmm_ro.smp_ready
        || __atomic_load_n(&g_pmm_headroom.low_headroom, __ATOMIC_ACQUIRE) != 0U) {
        int res = buddy_free_verified_locked(idx, 0);
        pmm_refresh_low_headroom_locked();
        return res;
    }

    uint32_t cpu = pmm_current_cpu_index();
    PmmPcpCache* pcp = &g_pcp[cpu];
    uintptr_t drained[PMM_PCP_BATCH];
    uint32_t drain_count = 0;

    spinlock_acquire(&pcp->lock);
    uint32_t cnt = pcp->count;
    if (cnt >= PMM_PCP_CAPACITY) {
        for (uint32_t i = 0; i < PMM_PCP_BATCH; i++) {
            drained[i] = pcp->pages[--cnt];
        }
        drain_count = PMM_PCP_BATCH;
    }
    pmm_meta_store(idx, pmm_meta_pack(0, 0, 0, PAGE_STATE_PCP, 0, PMM_FRAME_FREE, 0));
    pcp->pages[cnt++] = paddr;
    __atomic_store_n(&pcp->count, cnt, __ATOMIC_RELEASE);
    spinlock_release(&pcp->lock);

    for (uint32_t i = 0; i < drain_count; i++) {
        size_t d_idx = paddr_to_idx(drained[i]);
        if (d_idx != SIZE_MAX) {
            (void)buddy_free_verified_locked(d_idx, 0);
        }
    }
    pmm_refresh_low_headroom_locked();
    return 0;
}

// Outlined cold PCP refill path so pcp_alloc_order0() has no local array and
// avoids stack-canary / 208B frame overhead on the hot PCP pop path.
static __attribute__((noinline)) uintptr_t pcp_refill_slow(
    PmmAllocationClass allocation_class) {
    uint64_t flags = spinlock_acquire_irqsave(&g_pmm_lock);
    uintptr_t result = buddy_alloc_locked(0, allocation_class);
    if (result != 0
        && __atomic_load_n(&g_pmm_headroom.low_headroom, __ATOMIC_RELAXED) == 0U) {
        uintptr_t refill[PMM_PCP_BATCH - 1U];
        uint32_t refilled = 0;
        for (uint32_t i = 0; i < PMM_PCP_BATCH - 1U; i++) {
            if (pmm_below_user_headroom_locked(PMM_PCP_BATCH + 1U)) break;
            uintptr_t extra = buddy_alloc_locked(0, PMM_ALLOC_USER);
            if (extra == 0) break;
            refill[refilled++] = extra;
        }
        if (refilled > 0) {
            // Re-read logical CPU index with IRQs disabled under g_pmm_lock.
            PmmPcpCache* pcp = &g_pcp[pmm_current_cpu_index()];
            uint32_t pushed = 0;
            spinlock_acquire(&pcp->lock);
            uint32_t cnt = pcp->count;
            while (pushed < refilled && cnt < PMM_PCP_CAPACITY) {
                uintptr_t p = refill[pushed++];
                size_t idx = paddr_to_idx(p);
                pmm_meta_store(idx, pmm_meta_pack(0, 0, 0, PAGE_STATE_PCP, 0,
                                                  PMM_FRAME_FREE, 0));
                pcp->pages[cnt++] = p;
            }
            __atomic_store_n(&pcp->count, cnt, __ATOMIC_RELEASE);
            spinlock_release(&pcp->lock);
            for (uint32_t i = pushed; i < refilled; i++) {
                size_t idx = paddr_to_idx(refill[i]);
                if (idx != SIZE_MAX) {
                    (void)buddy_free_verified_locked(idx, 0);
                }
            }
            pmm_refresh_low_headroom_locked();
        }
    }
    spinlock_release(&g_pmm_lock);
    spinlock_irq_restore(flags);
    return result;
}

static uintptr_t pcp_alloc_order0(PmmAllocationClass allocation_class) {
    if (__builtin_expect(!g_pmm_ro.smp_ready, 0)) {
        return buddy_alloc(0, allocation_class);
    }
    if (g_pmm_ro.commit_pool_ready && allocation_class == PMM_ALLOC_COMMITTED
        && __atomic_load_n(&g_pmm_buddy.committed_pages, __ATOMIC_ACQUIRE) == 0) {
        return buddy_alloc(0, allocation_class);
    }

    uint32_t cpu = pmm_current_cpu_index();
    PmmPcpCache* pcp = &g_pcp[cpu];
    uint64_t pcp_flags = spinlock_acquire_irqsave(&pcp->lock);
    uint32_t cnt = pcp->count;
    if (__builtin_expect(cnt > 0U, 1)) {
        uintptr_t paddr = pcp->pages[--cnt];
        __atomic_store_n(&pcp->count, cnt, __ATOMIC_RELEASE);
        size_t idx = paddr_to_idx(paddr);
        pmm_meta_store(idx, pmm_meta_pack(1, 0, 0, PAGE_STATE_ALLOCATED_HEAD, 0,
                                          PMM_FRAME_PRIVATE, 0));
        spinlock_release(&pcp->lock);
        spinlock_irq_restore(pcp_flags);
        return paddr;
    }
    spinlock_release(&pcp->lock);
    spinlock_irq_restore(pcp_flags);

    return pcp_refill_slow(allocation_class);
}

// ============================================================================
// Initialization helpers
// ============================================================================

// Free a contiguous range of pages by splitting into largest aligned blocks
static void buddy_free_range(size_t first, size_t last) {
    size_t pos = first;
    while (pos < last) {
        int max_order = 0;
        for (int o = BUDDY_MAX_ORDER; o >= 0; o--) {
            size_t sz = block_size(o);
            if ((pos & (sz - 1U)) == 0U && pos + sz <= last) {
                max_order = o;
                break;
            }
        }
        mark_block_free_full(pos, max_order);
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
        if (!r.size || (r.base & (PAGE_SIZE - 1U)) || (r.size & (PAGE_SIZE - 1U))
            || r.size > UINTPTR_MAX - r.base) return 0;
        for (size_t j = 0; j < i; j++) {
            BootRamRange other = map->banks[j];
            if (r.base < other.base + other.size && other.base < r.base + r.size) return 0;
        }
        if (slots > SIZE_MAX - 1023U) return 0;
        size_t offset = (r.base / PAGE_SIZE) & 1023U;
        slots = ((slots + 1023U - offset) & ~1023UL) + offset;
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
    if (!slots || slots > (SIZE_MAX - PAGE_SIZE + 1U) / sizeof(uint64_t)) return 0;
    return (slots * sizeof(uint64_t) + PAGE_SIZE - 1U) & ~(size_t)(PAGE_SIZE - 1U);
}

static void reserve_range(uintptr_t base, size_t size) {
    uint64_t reserved_val = pmm_meta_pack(0, 0, 0, PAGE_STATE_RESERVED,
                                          ORDER_INVALID, PMM_FRAME_FREE, 0);
    for (size_t i = 0; i < g_pmm_ro.bank_count; i++) {
        PmmBank bank = g_pmm_ro.banks[i];
        uintptr_t end = base + size;
        uintptr_t top = bank.base + bank.pages * PAGE_SIZE;
        uintptr_t lo = base > bank.base ? base : bank.base;
        uintptr_t hi = end < top ? end : top;
        if (hi <= lo) continue;
        size_t first = bank.first + (lo - bank.base) / PAGE_SIZE;
        size_t last = bank.first + (hi - bank.base + PAGE_SIZE - 1U) / PAGE_SIZE;
        for (size_t idx = first; idx < last; idx++) {
            g_pmm_ro.page_meta[idx] = reserved_val;
        }
    }
}

int pmm_init_map(const BootMemoryMap* map, uintptr_t metadata, size_t metadata_bytes) {
    return pmm_init_mapped(map, metadata, physical_to_kernel(metadata), metadata_bytes);
}

int pmm_init_mapped(const BootMemoryMap* map, uintptr_t metadata, void* metadata_pointer,
                    size_t metadata_bytes) {
    g_pmm_ro = (PmmReadMostly){ 0 };
    spinlock_init(&g_pmm_lock);
    g_pmm_buddy = (PmmBuddyState){ 0 };
    g_pmm_headroom.low_headroom = 0;
    g_pmm_rejected.rejected_frees = 0;
    for (uint32_t c = 0; c < PMM_PCP_MAX_CPUS; c++) {
        spinlock_init(&g_pcp[c].lock);
        g_pcp[c].count = 0;
    }

    size_t needed = pmm_metadata_size(map);
    if (!needed || !metadata || !metadata_pointer
        || ((uintptr_t)metadata_pointer & (PAGE_SIZE - 1U))
        || (metadata & (PAGE_SIZE - 1U)) || metadata_bytes < needed
        || metadata_bytes > UINTPTR_MAX - metadata
        || metadata_bytes > UINTPTR_MAX - (uintptr_t)metadata_pointer) {
        return -1;
    }
    int contained = 0;
    for (size_t i = 0; i < map->bank_count; i++) {
        BootRamRange r = map->banks[i];
        if (metadata >= r.base && metadata - r.base < r.size
            && metadata_bytes <= r.size - (metadata - r.base)) {
            contained = 1;
        }
    }
    if (!contained) return -1;
    for (size_t i = 0; i < map->reserved_count; i++) {
        BootRamRange r = map->reserved[i];
        if (metadata < r.base + r.size && r.base < metadata + metadata_bytes) {
            return -1;
        }
    }

    g_pmm_ro.total_pages = map_slots(map);
    size_t first = 0;
    for (size_t i = 0; i < map->bank_count; i++) {
        size_t offset = (map->banks[i].base / PAGE_SIZE) & 1023U;
        first = ((first + 1023U - offset) & ~1023UL) + offset;
        size_t pages = map->banks[i].size / PAGE_SIZE;
        g_pmm_ro.banks[g_pmm_ro.bank_count++] = (PmmBank){
            map->banks[i].base, pages, first,
        };
        first += pages;
        g_pmm_ro.physical_pages += pages;
    }
    g_pmm_ro.bank0_base = g_pmm_ro.banks[0].base;
    g_pmm_ro.bank0_pages = g_pmm_ro.banks[0].pages;
    g_pmm_ro.bank0_first = g_pmm_ro.banks[0].first;
    g_pmm_ro.page_meta = (uint64_t*)metadata_pointer;

    uint64_t reserved_val = pmm_meta_pack(0, 0, 0, PAGE_STATE_RESERVED,
                                          ORDER_INVALID, PMM_FRAME_FREE, 0);
    uint64_t free_tail_val = pmm_meta_pack(0, 0, 0, PAGE_STATE_FREE_TAIL,
                                           ORDER_INVALID, PMM_FRAME_FREE, 0);
    for (size_t i = 0; i < g_pmm_ro.total_pages; i++) {
        g_pmm_ro.page_meta[i] = reserved_val;
    }
    for (size_t i = 0; i < g_pmm_ro.bank_count; i++) {
        PmmBank bank = g_pmm_ro.banks[i];
        for (size_t j = 0; j < bank.pages; j++) {
            g_pmm_ro.page_meta[bank.first + j] = free_tail_val;
        }
    }

    reserve_range(0, PAGE_SIZE);
    reserve_range(metadata, metadata_bytes);
    for (size_t i = 0; i < map->reserved_count; i++) {
        reserve_range(map->reserved[i].base, map->reserved[i].size);
    }

    for (size_t i = 0; i < g_pmm_ro.bank_count; i++) {
        PmmBank bank = g_pmm_ro.banks[i];
        size_t idx = bank.first;
        size_t end = idx + bank.pages;
        while (idx < end) {
            if (pmm_meta_state(g_pmm_ro.page_meta[idx]) == PAGE_STATE_RESERVED) {
                idx++;
                continue;
            }
            size_t begin = idx;
            while (idx < end
                   && pmm_meta_state(g_pmm_ro.page_meta[idx]) != PAGE_STATE_RESERVED) {
                idx++;
            }
            buddy_free_range(begin, idx);
            g_pmm_buddy.free_pages += idx - begin;
        }
    }
    g_pmm_ro.reserved_pages = g_pmm_ro.total_pages - g_pmm_buddy.free_pages;
    LOG_INFO0("PMM: Buddy allocator online.\n");
    LOG_INFO_U("  Total pages: ", g_pmm_ro.physical_pages);
    LOG_INFO_U("  Free pages:  ", g_pmm_buddy.free_pages);
    return 0;
}

void pmm_init(uintptr_t ram_base, size_t ram_size, uintptr_t kernel_end) {
    BootMemoryMap map = {.banks = {{ram_base, ram_size}}, .bank_count = 1};
    if (kernel_end < ram_base || kernel_end > UINTPTR_MAX - PAGE_SIZE + 1U) {
        (void)pmm_init_map(NULL, 0, 0);
        return;
    }
    if (kernel_end > ram_base) {
        map.reserved[0] = (BootRamRange){ram_base, kernel_end - ram_base};
        map.reserved_count = 1;
    }
    uintptr_t meta = (kernel_end + PAGE_SIZE - 1U) & ~(uintptr_t)(PAGE_SIZE - 1U);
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
    if (order == 0) return pcp_alloc_order0(PMM_ALLOC_KERNEL);
    return buddy_alloc(order, PMM_ALLOC_KERNEL);
}

void pmm_free_pages(uintptr_t paddr, int order) {
    if (order == 0) {
        pmm_free_page(paddr);
        return;
    }

    int need_lock = g_pmm_ro.smp_ready;
    uint64_t flags = 0;
    if (need_lock) flags = spinlock_acquire_irqsave(&g_pmm_lock);

    int ok = 0;
    size_t idx = (order > 0 && order <= BUDDY_MAX_ORDER) ? paddr_to_idx(paddr) : SIZE_MAX;
    if (idx != SIZE_MAX
        && block_metadata_matches(idx, order, PAGE_STATE_ALLOCATED_HEAD,
                                  PAGE_STATE_ALLOCATED_TAIL)) {
        uint64_t hw = pmm_meta_load(idx);
        int meta_ok = (pmm_meta_ref(hw) == 1U && pmm_meta_pin(hw) == 0U
                       && pmm_meta_credit(hw) == 0U && pmm_meta_claim(hw) == 0U);
#ifdef NEVA_PMM_DEBUG
        if (meta_ok) {
            size_t pages = block_size(order);
            for (size_t i = 1; i < pages; i++) {
                uint64_t tw = pmm_meta_load(idx + i);
                if (pmm_meta_ref(tw) != 1U || pmm_meta_pin(tw) != 0U
                    || pmm_meta_credit(tw) != 0U || pmm_meta_claim(tw) != 0U) {
                    meta_ok = 0;
                    break;
                }
            }
        }
#endif
        if (meta_ok && buddy_free_verified_locked(idx, order) == 0) {
            pmm_refresh_low_headroom_locked();
            ok = 1;
        } else if (!meta_ok) {
            pmm_record_rejected_free();
        }
    } else {
        pmm_record_rejected_free();
    }

    if (need_lock) {
        spinlock_release(&g_pmm_lock);
        spinlock_irq_restore(flags);
    }
    if (!ok) {
        LOG_WARN0("PMM: rejected invalid block free\n");
    }
}

// ============================================================================
// Lock-free atomic order-0 frame ownership & pinning
// ============================================================================

int pmm_frame_acquire(uintptr_t paddr) {
    size_t idx = paddr_to_idx(paddr);
    if (__builtin_expect(idx == SIZE_MAX, 0)) return -1;

    uint64_t old = pmm_meta_load(idx);
    for (;;) {
        uint16_t ref = pmm_meta_ref(old);
        if (pmm_meta_state(old) != PAGE_STATE_ALLOCATED_HEAD
            || pmm_meta_order(old) != 0U || ref == 0U || ref == UINT16_MAX) {
            return -1;
        }
        uint64_t next = old + PMM_META_REF_ONE;
        if (pmm_meta_cas(idx, &old, next)) return 0;
    }
}

int pmm_frame_release(uintptr_t paddr) {
    size_t idx = paddr_to_idx(paddr);
    if (__builtin_expect(idx == SIZE_MAX, 0)) {
        pmm_record_rejected_free();
        return -1;
    }

    uint64_t old = pmm_meta_load(idx);
    for (;;) {
        uint16_t ref = pmm_meta_ref(old);
        if (pmm_meta_state(old) != PAGE_STATE_ALLOCATED_HEAD
            || pmm_meta_order(old) != 0U || ref == 0U
            || pmm_meta_credit(old) != 0U || pmm_meta_claim(old) != 0U) {
            pmm_record_rejected_free();
            return -1;
        }
        if (ref > 1U || pmm_meta_pin(old) != 0U) {
            uint64_t next = old - PMM_META_REF_ONE;
            if (pmm_meta_cas(idx, &old, next)) return 0;
            continue;
        }
        uint64_t freeing = pmm_meta_pack(0, 0, 0, PAGE_STATE_FREEING, 0,
                                         PMM_FRAME_FREE, 0);
        if (pmm_meta_cas(idx, &old, freeing)) {
            return pcp_free_order0(paddr, idx);
        }
    }
}

int pmm_frame_share(uintptr_t paddr, int committed_private) {
    size_t idx = paddr_to_idx(paddr);
    if (__builtin_expect(idx == SIZE_MAX, 0)) return -1;

    uint64_t old = pmm_meta_load(idx);
    for (;;) {
        uint16_t ref = pmm_meta_ref(old);
        uint16_t credit = pmm_meta_credit(old);
        if (pmm_meta_state(old) != PAGE_STATE_ALLOCATED_HEAD
            || pmm_meta_order(old) != 0U || ref == 0U || ref == UINT16_MAX
            || (committed_private && credit == UINT16_MAX)) {
            return -1;
        }
        uint64_t next = old + PMM_META_REF_ONE
            + (committed_private ? PMM_META_CREDIT_ONE : 0ULL);
        if (pmm_meta_cas(idx, &old, next)) return 0;
    }
}

void pmm_frame_share_rollback(uintptr_t paddr, int committed_private) {
    size_t idx = paddr_to_idx(paddr);
    if (idx == SIZE_MAX) {
        pmm_record_rejected_free();
        return;
    }
    uint64_t flags = spinlock_acquire_irqsave(&g_pmm_lock);
    uint64_t old = pmm_meta_load(idx);
    for (;;) {
        if (pmm_meta_state(old) != PAGE_STATE_ALLOCATED_HEAD
            || pmm_meta_order(old) != 0U) {
            pmm_record_rejected_free();
            break;
        }
        uint16_t ref = pmm_meta_ref(old);
        uint16_t claims = pmm_meta_claim(old) != 0U ? 1U : 0U;
        if (ref <= claims) {
            pmm_record_rejected_free();
            break;
        }
        uint16_t mappings_after = (uint16_t)(ref - claims - 1U);
        uint16_t desired_credits = mappings_after > 0U
            ? (uint16_t)(mappings_after - 1U) : 0U;
        uint16_t credit = pmm_meta_credit(old);
        uint64_t next = old - PMM_META_REF_ONE;
        int add_committed = 0;
        if (committed_private && credit > desired_credits) {
            next -= PMM_META_CREDIT_ONE;
        } else if (committed_private) {
            add_committed = 1;
        }
        if (pmm_meta_cas_under_pmm_lock(idx, &old, next)) {
            if (add_committed) {
                g_pmm_buddy.committed_pages++;
                pmm_refresh_low_headroom_locked();
                if (__atomic_load_n(&g_pmm_headroom.low_headroom, __ATOMIC_RELAXED)) {
                    pmm_pcp_drain_all_locked();
                    pmm_refresh_low_headroom_locked();
                }
            }
            break;
        }
    }
    spinlock_release(&g_pmm_lock);
    spinlock_irq_restore(flags);
}

static __attribute__((noinline)) int pmm_frame_mapping_release_cow_slow(
    uintptr_t paddr, size_t idx) {
    uint64_t flags = spinlock_acquire_irqsave(&g_pmm_lock);
    int result = 0;
    int free_now = 0;
    uint64_t old = pmm_meta_load(idx);
    for (;;) {
        if (pmm_meta_state(old) != PAGE_STATE_ALLOCATED_HEAD
            || pmm_meta_order(old) != 0U) {
            result = -1;
            break;
        }
        uint16_t ref = pmm_meta_ref(old);
        uint16_t claims = pmm_meta_claim(old) != 0U ? 1U : 0U;
        if (ref <= claims) {
            result = -1;
            break;
        }
        uint16_t mappings_after = (uint16_t)(ref - claims - 1U);
        uint16_t desired_credits = mappings_after > 0U
            ? (uint16_t)(mappings_after - 1U) : 0U;
        uint16_t credit = pmm_meta_credit(old);
        uint16_t released = credit > desired_credits
            ? (uint16_t)(credit - desired_credits) : 0U;
        if (released > g_pmm_buddy.committed_pages) {
            result = -1;
            break;
        }
        uint16_t new_ref = (uint16_t)(ref - 1U);
        uint16_t pin = pmm_meta_pin(old);
        uint64_t next;
        if (new_ref == 0U && pin == 0U) {
            next = pmm_meta_pack(0, 0, 0, PAGE_STATE_FREEING, 0,
                                 PMM_FRAME_FREE, 0);
            free_now = 1;
        } else {
            next = old - PMM_META_REF_ONE
                - ((uint64_t)released << PMM_META_CREDIT_SHIFT);
            free_now = 0;
        }
        if (pmm_meta_cas_under_pmm_lock(idx, &old, next)) {
            if (released > 0U) {
                g_pmm_buddy.committed_pages -= released;
                pmm_refresh_low_headroom_locked();
            }
            break;
        }
    }
    if (result == 0 && free_now) {
        result = pcp_or_buddy_free_under_pmm_lock(paddr, idx);
    } else if (result < 0) {
        pmm_record_rejected_free();
    }
    spinlock_release(&g_pmm_lock);
    spinlock_irq_restore(flags);
    return result;
}

int pmm_frame_mapping_release(uintptr_t paddr) {
    size_t idx = paddr_to_idx(paddr);
    if (__builtin_expect(idx == SIZE_MAX, 0)) {
        pmm_record_rejected_free();
        return -1;
    }

    uint64_t old = pmm_meta_load(idx);
    for (;;) {
        if (pmm_meta_state(old) != PAGE_STATE_ALLOCATED_HEAD
            || pmm_meta_order(old) != 0U) {
            pmm_record_rejected_free();
            return -1;
        }
        if (__builtin_expect(pmm_meta_credit(old) != 0U
                             || pmm_meta_claim(old) != 0U, 0)) {
            return pmm_frame_mapping_release_cow_slow(paddr, idx);
        }
        uint16_t ref = pmm_meta_ref(old);
        if (ref == 0U) {
            pmm_record_rejected_free();
            return -1;
        }
        if (ref > 1U || pmm_meta_pin(old) != 0U) {
            uint64_t next = old - PMM_META_REF_ONE;
            if (pmm_meta_cas(idx, &old, next)) return 0;
            continue;
        }
        uint64_t freeing = pmm_meta_pack(0, 0, 0, PAGE_STATE_FREEING, 0,
                                         PMM_FRAME_FREE, 0);
        if (pmm_meta_cas(idx, &old, freeing)) {
            return pcp_free_order0(paddr, idx);
        }
    }
}

int pmm_cow_claim(uintptr_t paddr) {
    size_t idx = paddr_to_idx(paddr);
    if (idx == SIZE_MAX) return -1;

    uint64_t flags = spinlock_acquire_irqsave(&g_pmm_lock);
    int result = 0;
    uint64_t old = pmm_meta_load(idx);
    for (;;) {
        if (pmm_meta_state(old) != PAGE_STATE_ALLOCATED_HEAD
            || pmm_meta_order(old) != 0U) {
            result = -1;
            break;
        }
        if (pmm_meta_claim(old) != 0U) {
            result = 1;
            break;
        }
        if (pmm_meta_kind(old) != PMM_FRAME_PRIVATE
            || pmm_meta_credit(old) == 0U
            || pmm_meta_ref(old) == UINT16_MAX) {
            result = -1;
            break;
        }
        uint64_t next = (old - PMM_META_CREDIT_ONE + PMM_META_REF_ONE)
            | PMM_META_CLAIM_BIT;
        if (pmm_meta_cas_under_pmm_lock(idx, &old, next)) {
            result = 0;
            break;
        }
    }
    spinlock_release(&g_pmm_lock);
    spinlock_irq_restore(flags);
    return result;
}

void pmm_cow_claim_commit(uintptr_t paddr) {
    size_t idx = paddr_to_idx(paddr);
    if (idx == SIZE_MAX) {
        pmm_record_rejected_free();
        return;
    }

    uint64_t flags = spinlock_acquire_irqsave(&g_pmm_lock);
    int valid = 0;
    int free_now = 0;
    uint64_t old = pmm_meta_load(idx);
    for (;;) {
        if (pmm_meta_state(old) != PAGE_STATE_ALLOCATED_HEAD
            || pmm_meta_order(old) != 0U
            || pmm_meta_claim(old) == 0U || pmm_meta_ref(old) == 0U
            || g_pmm_buddy.committed_pages == 0U) {
            break;
        }
        uint16_t new_ref = (uint16_t)(pmm_meta_ref(old) - 1U);
        uint16_t pin = pmm_meta_pin(old);
        uint64_t next;
        if (new_ref == 0U && pin == 0U) {
            next = pmm_meta_pack(0, 0, 0, PAGE_STATE_FREEING, 0,
                                 PMM_FRAME_FREE, 0);
            free_now = 1;
        } else {
            next = (old & ~PMM_META_CLAIM_BIT) - PMM_META_REF_ONE;
            free_now = 0;
        }
        if (pmm_meta_cas_under_pmm_lock(idx, &old, next)) {
            g_pmm_buddy.committed_pages--;
            pmm_refresh_low_headroom_locked();
            valid = 1;
            break;
        }
    }
    if (valid && free_now) {
        (void)pcp_or_buddy_free_under_pmm_lock(paddr, idx);
    } else if (!valid) {
        pmm_record_rejected_free();
    }
    spinlock_release(&g_pmm_lock);
    spinlock_irq_restore(flags);
}

void pmm_cow_claim_abort(uintptr_t paddr) {
    size_t idx = paddr_to_idx(paddr);
    if (idx == SIZE_MAX) {
        pmm_record_rejected_free();
        return;
    }

    uint64_t flags = spinlock_acquire_irqsave(&g_pmm_lock);
    int valid = 0;
    int free_now = 0;
    uint64_t old = pmm_meta_load(idx);
    for (;;) {
        if (pmm_meta_state(old) != PAGE_STATE_ALLOCATED_HEAD
            || pmm_meta_order(old) != 0U
            || pmm_meta_claim(old) == 0U || pmm_meta_ref(old) == 0U) {
            break;
        }
        uint16_t new_ref = (uint16_t)(pmm_meta_ref(old) - 1U);
        uint16_t pin = pmm_meta_pin(old);
        uint16_t credit = pmm_meta_credit(old);
        uint16_t desired_credits = new_ref > 0U
            ? (uint16_t)(new_ref - 1U) : 0U;
        int return_credit_to_frame = (credit < desired_credits);
        int release_committed = (!return_credit_to_frame
                                 && g_pmm_buddy.committed_pages > 0U);
        int reject_credit = (!return_credit_to_frame && !release_committed);
        uint64_t next;
        if (new_ref == 0U && pin == 0U) {
            next = pmm_meta_pack(0, 0, 0, PAGE_STATE_FREEING, 0,
                                 PMM_FRAME_FREE, 0);
            free_now = 1;
        } else {
            next = (old & ~PMM_META_CLAIM_BIT) - PMM_META_REF_ONE;
            if (return_credit_to_frame) next += PMM_META_CREDIT_ONE;
            free_now = 0;
        }
        if (pmm_meta_cas_under_pmm_lock(idx, &old, next)) {
            if (release_committed) {
                g_pmm_buddy.committed_pages--;
                pmm_refresh_low_headroom_locked();
            } else if (reject_credit) {
                pmm_record_rejected_free();
            }
            valid = 1;
            break;
        }
    }
    if (valid && free_now) {
        (void)pcp_or_buddy_free_under_pmm_lock(paddr, idx);
    } else if (!valid) {
        pmm_record_rejected_free();
    }
    spinlock_release(&g_pmm_lock);
    spinlock_irq_restore(flags);
}

int pmm_frame_pin(uintptr_t paddr) {
    size_t idx = paddr_to_idx(paddr);
    if (__builtin_expect(idx == SIZE_MAX, 0)) return -1;

    uint64_t old = pmm_meta_load(idx);
    for (;;) {
        uint16_t pin = pmm_meta_pin(old);
        if (pmm_meta_state(old) != PAGE_STATE_ALLOCATED_HEAD
            || pmm_meta_order(old) != 0U || pmm_meta_ref(old) == 0U
            || pin == UINT16_MAX) {
            return -1;
        }
        uint64_t next = old + PMM_META_PIN_ONE;
        if (pmm_meta_cas(idx, &old, next)) return 0;
    }
}

int pmm_frame_unpin(uintptr_t paddr) {
    size_t idx = paddr_to_idx(paddr);
    if (__builtin_expect(idx == SIZE_MAX, 0)) return -1;

    uint64_t old = pmm_meta_load(idx);
    for (;;) {
        uint16_t pin = pmm_meta_pin(old);
        if (pmm_meta_state(old) != PAGE_STATE_ALLOCATED_HEAD
            || pmm_meta_order(old) != 0U || pin == 0U) {
            return -1;
        }
        if (pin > 1U || pmm_meta_ref(old) != 0U) {
            uint64_t next = old - PMM_META_PIN_ONE;
            if (pmm_meta_cas(idx, &old, next)) return 0;
            continue;
        }
        uint64_t freeing = pmm_meta_pack(0, 0, 0, PAGE_STATE_FREEING, 0,
                                         PMM_FRAME_FREE, 0);
        if (pmm_meta_cas(idx, &old, freeing)) {
            return pcp_free_order0(paddr, idx);
        }
    }
}

int pmm_frame_set_kind(uintptr_t paddr, PmmFrameKind kind) {
    size_t idx = paddr_to_idx(paddr);
    if (__builtin_expect(idx == SIZE_MAX, 0)) return -1;

    uint64_t kind_bits = ((uint64_t)kind & PMM_META_U4_MASK) << PMM_META_KIND_SHIFT;
    uint64_t old = pmm_meta_load(idx);
    for (;;) {
        if (pmm_meta_state(old) != PAGE_STATE_ALLOCATED_HEAD
            || pmm_meta_order(old) != 0U) {
            return -1;
        }
        uint64_t next = (old & ~PMM_META_KIND_MASK) | kind_bits;
        if (next == old) return 0;
        if (pmm_meta_cas(idx, &old, next)) return 0;
    }
}

uint32_t pmm_frame_refcount(uintptr_t paddr) {
    size_t idx = paddr_to_idx(paddr);
    if (idx == SIZE_MAX) return 0;
    uint64_t w = pmm_meta_load(idx);
    if (pmm_meta_state(w) != PAGE_STATE_ALLOCATED_HEAD || pmm_meta_order(w) != 0U) {
        return 0;
    }
    return pmm_meta_ref(w);
}

uint32_t pmm_frame_pincount(uintptr_t paddr) {
    size_t idx = paddr_to_idx(paddr);
    if (idx == SIZE_MAX) return 0;
    uint64_t w = pmm_meta_load(idx);
    if (pmm_meta_state(w) != PAGE_STATE_ALLOCATED_HEAD || pmm_meta_order(w) != 0U) {
        return 0;
    }
    return pmm_meta_pin(w);
}

PmmFrameKind pmm_frame_kind(uintptr_t paddr) {
    size_t idx = paddr_to_idx(paddr);
    if (idx == SIZE_MAX) return PMM_FRAME_FREE;
    uint64_t w = pmm_meta_load(idx);
    if (pmm_meta_state(w) != PAGE_STATE_ALLOCATED_HEAD || pmm_meta_order(w) != 0U) {
        return PMM_FRAME_FREE;
    }
    return pmm_meta_kind(w);
}

// ============================================================================
// Invariant checks & queries
// ============================================================================

static int pmm_check_invariants_locked(void) {
    pmm_pcp_drain_all_locked();
    if (!g_pmm_ro.page_meta || g_pmm_ro.reserved_pages > g_pmm_ro.total_pages
        || g_pmm_buddy.free_pages > g_pmm_ro.total_pages - g_pmm_ro.reserved_pages) {
        pmm_refresh_low_headroom_locked();
        return -1;
    }

    size_t idx = 0;
    size_t scanned_free = 0;
    size_t scanned_reserved = 0;
    while (idx < g_pmm_ro.total_pages) {
        uint64_t w = pmm_meta_load(idx);
        PageState state = pmm_meta_state(w);
        if (state == PAGE_STATE_RESERVED) {
            if (pmm_meta_order(w) != ORDER_INVALID || pmm_meta_ref(w)
                || pmm_meta_pin(w) || pmm_meta_credit(w) || pmm_meta_claim(w)
                || pmm_meta_kind(w) != PMM_FRAME_FREE) {
                return -1;
            }
            scanned_reserved++;
            idx++;
            continue;
        }
        if (state != PAGE_STATE_FREE_HEAD && state != PAGE_STATE_ALLOCATED_HEAD) {
            return -1;
        }
        int order = (int)pmm_meta_order(w);
        if (order < 0 || order > BUDDY_MAX_ORDER) return -1;
        PageState tail = state == PAGE_STATE_FREE_HEAD
            ? PAGE_STATE_FREE_TAIL : PAGE_STATE_ALLOCATED_TAIL;
        if (!block_metadata_matches_full(idx, order, state, tail)) return -1;

        size_t pages = block_size(order);
        for (size_t i = 0; i < pages; i++) {
            uint64_t pw = pmm_meta_load(idx + i);
            if (state == PAGE_STATE_FREE_HEAD) {
                if (pmm_meta_ref(pw) != 0 || pmm_meta_pin(pw) != 0
                    || pmm_meta_credit(pw) != 0 || pmm_meta_claim(pw) != 0
                    || pmm_meta_kind(pw) != PMM_FRAME_FREE) {
                    return -1;
                }
            } else if ((pmm_meta_ref(pw) == 0 && pmm_meta_pin(pw) == 0)
                       || pmm_meta_claim(pw) > 1U
                       || pmm_meta_credit(pw) > pmm_meta_ref(pw)) {
                return -1;
            }
        }

        if (state == PAGE_STATE_FREE_HEAD) scanned_free += pages;
        if (state == PAGE_STATE_FREE_HEAD && order < BUDDY_MAX_ORDER) {
            size_t buddy = idx ^ pages;
            size_t pair_lo = idx < buddy ? idx : buddy;
            if (block_in_bank(pair_lo, block_size(order + 1))
                && buddy < g_pmm_ro.total_pages) {
                uint64_t bw = pmm_meta_load(buddy);
                if (pmm_meta_state(bw) == PAGE_STATE_FREE_HEAD
                    && pmm_meta_order(bw) == (uint32_t)order) {
                    return -1;
                }
            }
        }
        idx += pages;
    }

    size_t listed_free_pages = 0;
    for (int order = 0; order < BUDDY_NR_ORDERS; order++) {
        BuddyNode* node = g_pmm_buddy.free_lists[order];
        BuddyNode* prev = NULL;
        size_t visited = 0;
        while (node) {
            if (visited++ >= g_pmm_ro.total_pages) return -1;
            if (node->magic != BUDDY_FREE_MAGIC || node->prev != prev) return -1;
            uintptr_t paddr = kernel_to_physical(node);
            size_t node_idx = paddr_to_idx(paddr);
            if (node_idx == SIZE_MAX) return -1;
            if (!block_metadata_matches_full(node_idx, order, PAGE_STATE_FREE_HEAD,
                                             PAGE_STATE_FREE_TAIL)) {
                return -1;
            }
            size_t pages = block_size(order);
            if (listed_free_pages > g_pmm_buddy.free_pages
                || pages > g_pmm_buddy.free_pages - listed_free_pages) {
                return -1;
            }
            listed_free_pages += pages;
            prev = node;
            node = node->next;
        }
    }
    return listed_free_pages == g_pmm_buddy.free_pages
        && scanned_free == g_pmm_buddy.free_pages
        && scanned_reserved == g_pmm_ro.reserved_pages ? 0 : -1;
}

int pmm_check_invariants(void) {
    int need_lock = g_pmm_ro.smp_ready;
    uint64_t flags = 0;
    if (need_lock) flags = spinlock_acquire_irqsave(&g_pmm_lock);
    int result = pmm_check_invariants_locked();
    pmm_refresh_low_headroom_locked();
    if (need_lock) {
        spinlock_release(&g_pmm_lock);
        spinlock_irq_restore(flags);
    }
    return result;
}

size_t pmm_free_count(void) {
    int need_lock = g_pmm_ro.smp_ready;
    uint64_t flags = 0;
    if (need_lock) flags = spinlock_acquire_irqsave(&g_pmm_lock);
    size_t result = g_pmm_buddy.free_pages + pmm_pcp_cached_total();
    if (need_lock) {
        spinlock_release(&g_pmm_lock);
        spinlock_irq_restore(flags);
    }
    return result;
}

size_t pmm_total_count(void) {
    return g_pmm_ro.physical_pages;
}

size_t pmm_rejected_free_count(void) {
    return __atomic_load_n(&g_pmm_rejected.rejected_frees, __ATOMIC_ACQUIRE);
}
