//
// Created by cv2 on 27.03.2026.
//
// Two-phase kernel allocator with per-CPU segregated slab caches:
//   Phase 1 (pre-MMU / host tests): 128 KB static BSS bootstrap heap
//   Phase 2 (post-PMM):
//     - Small allocations (<= 2048 B): lock-local per-CPU segregated slab
//       caches (16, 32, 64, 128, 256, 512, 1024, 2048 B) backed by 4 KiB PMM
//       pages, returning empty slab pages to PMM.
//     - Large allocations (> 2048 B): multi-region coalescing heap with O(1)
//       segregated size-class free bins and empty PMM region reclamation.
//

#include "physical_access.h"
#include <stdint.h>
#include <stddef.h>
#include "debug.h"
#include "memory.h"
#include "pmm.h"
#include "spinlock.h"
#include "thread.h"
#ifndef NEVA_HOST_TEST
#include "cpulocal.h"
#endif

// --- Bootstrap heap (phase 1, pre-PMM) ---
#define BOOTSTRAP_HEAP_SIZE (128 * 1024)  // 128 KB
#define ALIGNMENT       16
#define BLOCK_STATE_ALLOCATED 0xA110U
#define BLOCK_STATE_FREE      0xF4EEU
#define BLOCK_GUARD           0x4E56U
#define OWNER_REF_OFFSET_MASK ((1U << 25) - 1U)

// Block header: sits immediately before user data in HeapRegion allocations.
// Total block = header + user area, size is always aligned to 16 bytes.
typedef struct BlockHeader {
    uint32_t size;                  // Total block size including header (always 16-aligned)
    uint16_t state;                 // BLOCK_STATE_ALLOCATED or BLOCK_STATE_FREE
    uint16_t guard;                 // Detects malformed or partial headers
    struct BlockHeader* owner_next; // Next block in owner thread's allocation list
    NevaThread* owner;              // Owning thread, or NULL for untracked allocations
    uint32_t prev_size;             // Size of physically preceding block (0 at offset 0)
    uint32_t owner_prev_ref;        // 0 = head/none, else ((reg + 1) << 25) | (off >> 4)
#if defined(UINTPTR_MAX) && UINTPTR_MAX == 0xFFFFFFFFUL
    uint32_t _pad32[2];
#endif
} BlockHeader;

typedef struct FreeLinks {
    BlockHeader* prev;
    BlockHeader* next;
} FreeLinks;

#define HEADER_SIZE     sizeof(BlockHeader)
#define MIN_BLOCK       (HEADER_SIZE + ALIGNMENT)

_Static_assert(sizeof(BlockHeader) == 32, "BlockHeader must remain 32 bytes");
_Static_assert(sizeof(FreeLinks) <= ALIGNMENT,
               "FreeLinks must fit inside minimum free block payload");

// --- Segregated free-list bins for HeapRegion ---
// Bins 0..13 cover exact 16-byte sizes 48..256; bins 14..23 cover power-of-2
// ranges from (256..512] up to (>128 KiB).
#define HEAP_EXACT_BINS  14U
#define HEAP_NUM_BINS    24U
#define MAX_HEAP_REGIONS 64
#define HEAP_GROW_ORDER  7   // 2^7 = 128 pages = 512 KB default growth step
#define HEAP_INIT_ORDER  10  // 2^10 = 1024 pages = 4 MB initial dynamic heap

typedef struct {
    uint8_t*     base;
    size_t       size;            // Total bytes in this region
    size_t       used;            // High-water mark (bytes consumed from start)
    int          pmm_order;       // PMM buddy order used for this region (-1 = BSS/vacant)
    uint32_t     last_block_size; // Size of tail block ending at used
    uint32_t     free_bin_mask;   // Bitmask of non-empty free_bins[]
    BlockHeader* free_bins[HEAP_NUM_BINS];
} HeapRegion;

typedef struct {
    _Alignas(64) SpinLock lock;
} HeapAlignedLock;

typedef struct {
    _Alignas(64) size_t rejected_frees;
} HeapRejectedStats;

_Static_assert(sizeof(HeapAlignedLock) == 64U, "HeapAlignedLock must occupy a cacheline");
_Static_assert(sizeof(HeapRejectedStats) == 64U, "HeapRejectedStats must occupy a cacheline");

static _Alignas(64) uint8_t bootstrap_heap[BOOTSTRAP_HEAP_SIZE];
static _Alignas(64) HeapRegion heap_regions[MAX_HEAP_REGIONS];
static _Alignas(64) int heap_region_count = 0;
static HeapAlignedLock g_heap_lock_line;
static HeapRejectedStats g_heap_rejected;

#define g_heap_lock (g_heap_lock_line.lock)

static inline void zero_payload_words(void* ptr, size_t payload_bytes) {
    uint64_t* words = (uint64_t*)ptr;
    size_t word_count = payload_bytes / sizeof(uint64_t);
    for (size_t i = 0; i < word_count; i++) {
        words[i] = 0;
    }
}

// ============================================================================
// Per-CPU Segregated Slab Allocator (Phase 2, <= 2048 B)
// ============================================================================

#ifndef NEVA_HOST_TEST

#define SLAB_NUM_CLASSES  8U
#define SLAB_MAX_SIZE     2048U
#define SLAB_HEADER_SIZE  128U
#define SLAB_PAGE_MAGIC   0x534C41424E455641ULL
#define SLAB_MAG_MAX      32U

typedef struct SlabPage {
    _Alignas(SLAB_HEADER_SIZE) uint64_t magic;
    struct SlabPage* prev;
    struct SlabPage* next;
    void*    freelist;
    uint32_t alloc_bitmap[8]; // 256 bits: 1 = live allocated object, 0 = free/cached
    uint16_t class_idx;
    uint16_t obj_size;
    uint16_t capacity;
    uint16_t checked_out;     // Objects not on slab->freelist (live + in CPU magazines)
    uint8_t  on_partial;
} SlabPage;

_Static_assert(sizeof(SlabPage) == SLAB_HEADER_SIZE, "SlabPage header must be 128 bytes");

typedef struct {
    _Alignas(64) SpinLock lock;
    SlabPage* partial_head;
    size_t    slab_pages;
} SlabClass;

typedef struct {
    void*    objs[SLAB_MAG_MAX];
    uint16_t count;
} SlabMagazine;

typedef struct {
    _Alignas(64) SpinLock lock;
    int64_t      live_bytes_delta;
    SlabMagazine cls[SLAB_NUM_CLASSES];
} CpuSlabCache;

_Static_assert((sizeof(SlabClass) % 64U) == 0U, "SlabClass must be cacheline-sized");
_Static_assert((sizeof(CpuSlabCache) % 64U) == 0U, "CpuSlabCache must be cacheline-sized");

static _Alignas(64) uint32_t g_slab_enabled = 0U;
static SlabClass g_slab_classes[SLAB_NUM_CLASSES];
static CpuSlabCache g_cpu_slabs[MAX_CPUS];

static inline uint32_t slab_current_cpu_index(void) {
    CpuLocal* cl = cpulocal_get();
    if (!cl) return 0U;
    uint32_t id = cl->cpu_id;
    return id < MAX_CPUS ? id : (id % MAX_CPUS);
}

static inline uint32_t slab_class_for_size(size_t size) {
    if (size <= 16U) return 0U;
    unsigned bits = (unsigned)(sizeof(unsigned long long) * 8U
                               - (unsigned)__builtin_clzll((unsigned long long)(size - 1U)));
    return bits - 4U;
}

static inline uint32_t slab_mag_capacity(uint32_t cls) {
    if (cls <= 4U) return 32U;
    if (cls == 5U) return 16U;
    if (cls == 6U) return 8U;
    return 4U;
}

static inline uint32_t slab_refill_batch(uint32_t cls) {
    if (cls <= 4U) return 16U;
    if (cls == 5U) return 7U;
    if (cls == 6U) return 3U;
    return 1U;
}

static void slab_partial_insert_locked(SlabClass* sc, SlabPage* slab) {
    if (slab->on_partial) return;
    slab->prev = NULL;
    slab->next = sc->partial_head;
    if (sc->partial_head) sc->partial_head->prev = slab;
    sc->partial_head = slab;
    slab->on_partial = 1U;
}

static void slab_partial_remove_locked(SlabClass* sc, SlabPage* slab) {
    if (!slab->on_partial) return;
    if (slab->prev) slab->prev->next = slab->next;
    else if (sc->partial_head == slab) sc->partial_head = slab->next;
    if (slab->next) slab->next->prev = slab->prev;
    slab->prev = NULL;
    slab->next = NULL;
    slab->on_partial = 0U;
}

static void slab_init_system(void) {
    for (uint32_t c = 0; c < SLAB_NUM_CLASSES; c++) {
        spinlock_init(&g_slab_classes[c].lock);
        g_slab_classes[c].partial_head = NULL;
        g_slab_classes[c].slab_pages = 0;
    }
    for (uint32_t cpu = 0; cpu < MAX_CPUS; cpu++) {
        spinlock_init(&g_cpu_slabs[cpu].lock);
        g_cpu_slabs[cpu].live_bytes_delta = 0;
        for (uint32_t c = 0; c < SLAB_NUM_CLASSES; c++) {
            g_cpu_slabs[cpu].cls[c].count = 0;
        }
    }
    __atomic_store_n(&g_slab_enabled, 1U, __ATOMIC_RELEASE);
}

static SlabPage* slab_create_page(uint32_t cls) {
    uintptr_t paddr = pmm_alloc_page();
    if (paddr == 0) return NULL;
    SlabPage* slab = (SlabPage*)physical_to_kernel(paddr);
    uint16_t obj_size = (uint16_t)(1U << (cls + 4U));
    uint16_t capacity = (uint16_t)((PAGE_SIZE - SLAB_HEADER_SIZE) / obj_size);

    slab->prev = NULL;
    slab->next = NULL;
    slab->class_idx = (uint16_t)cls;
    slab->obj_size = obj_size;
    slab->capacity = capacity;
    slab->checked_out = 0;
    slab->on_partial = 0;
    for (uint32_t i = 0; i < 8U; i++) {
        slab->alloc_bitmap[i] = 0U;
    }

    uint8_t* cursor = (uint8_t*)slab + SLAB_HEADER_SIZE;
    void* head = NULL;
    for (uint16_t i = capacity; i > 0U; i--) {
        uint8_t* obj = cursor + (size_t)(i - 1U) * obj_size;
        *(void**)obj = head;
        head = obj;
    }
    slab->freelist = head;
    __atomic_store_n(&slab->magic, SLAB_PAGE_MAGIC, __ATOMIC_RELEASE);
    (void)pmm_frame_set_kind(paddr, PMM_FRAME_SLAB);
    return slab;
}

static __attribute__((noinline)) void slab_return_batch_to_class(
    uint32_t cls, void* const* objs, uint32_t count) {
    if (count == 0U) return;
    SlabClass* sc = &g_slab_classes[cls];
    uintptr_t freed_pages[SLAB_MAG_MAX];
    uint32_t freed_count = 0U;

    uint64_t flags = spinlock_acquire_irqsave(&sc->lock);
    for (uint32_t i = 0; i < count; i++) {
        void* obj = objs[i];
        SlabPage* slab = (SlabPage*)((uintptr_t)obj & ~((uintptr_t)PAGE_SIZE - 1U));
        *(void**)obj = slab->freelist;
        slab->freelist = obj;
        if (slab->checked_out > 0U) slab->checked_out--;
        if (slab->checked_out == 0U) {
            slab_partial_remove_locked(sc, slab);
            if (sc->slab_pages > 0U) sc->slab_pages--;
            __atomic_store_n(&slab->magic, 0ULL, __ATOMIC_RELEASE);
            if (freed_count < SLAB_MAG_MAX) {
                freed_pages[freed_count++] = kernel_to_physical(slab);
            }
        } else if (!slab->on_partial) {
            slab_partial_insert_locked(sc, slab);
        }
    }
    spinlock_release(&sc->lock);
    spinlock_irq_restore(flags);

    for (uint32_t i = 0; i < freed_count; i++) {
        if (freed_pages[i] != 0) pmm_free_page(freed_pages[i]);
    }
}

static __attribute__((noinline)) void* slab_alloc_refill_slow(uint32_t cls) {
    SlabClass* sc = &g_slab_classes[cls];
    uint32_t want = slab_refill_batch(cls);
    void* batch[SLAB_MAG_MAX];
    uint32_t got = 0U;

    uint64_t flags = spinlock_acquire_irqsave(&sc->lock);
    while (got < want) {
        SlabPage* slab = sc->partial_head;
        if (!slab) {
            spinlock_release(&sc->lock);
            spinlock_irq_restore(flags);
            SlabPage* fresh = slab_create_page(cls);
            if (!fresh) break;
            flags = spinlock_acquire_irqsave(&sc->lock);
            sc->slab_pages++;
            slab_partial_insert_locked(sc, fresh);
            slab = fresh;
        }
        while (got < want && slab->freelist != NULL) {
            void* obj = slab->freelist;
            slab->freelist = *(void**)obj;
            slab->checked_out++;
            batch[got++] = obj;
        }
        if (slab->freelist == NULL) {
            slab_partial_remove_locked(sc, slab);
        }
    }
    spinlock_release(&sc->lock);
    spinlock_irq_restore(flags);

    if (got == 0U) return NULL;

    void* result = batch[0];
    size_t obj_size = (size_t)1U << (cls + 4U);
    SlabPage* res_slab = (SlabPage*)((uintptr_t)result & ~((uintptr_t)PAGE_SIZE - 1U));
    uint32_t res_slot = (uint32_t)(((uintptr_t)result
                                    - ((uintptr_t)res_slab + SLAB_HEADER_SIZE))
                                   >> (cls + 4U));
    __atomic_fetch_or(&res_slab->alloc_bitmap[res_slot >> 5],
                      1U << (res_slot & 31U), __ATOMIC_RELEASE);

    uint32_t leftover = 0U;
    uint32_t cap = slab_mag_capacity(cls);
    uint32_t cpu = slab_current_cpu_index();
    CpuSlabCache* cache = &g_cpu_slabs[cpu];
    flags = spinlock_acquire_irqsave(&cache->lock);
    cache->live_bytes_delta += (int64_t)obj_size;
    SlabMagazine* mag = &cache->cls[cls];
    for (uint32_t i = 1U; i < got; i++) {
        if (mag->count < cap) {
            mag->objs[mag->count++] = batch[i];
        } else {
            batch[leftover++] = batch[i];
        }
    }
    spinlock_release(&cache->lock);
    spinlock_irq_restore(flags);

    if (leftover > 0U) {
        slab_return_batch_to_class(cls, batch, leftover);
    }

    zero_payload_words(result, obj_size);
    return result;
}

static inline void* slab_alloc(size_t size) {
    uint32_t cls = slab_class_for_size(size);
    uint32_t cpu = slab_current_cpu_index();
    CpuSlabCache* cache = &g_cpu_slabs[cpu];
    uint64_t flags = spinlock_acquire_irqsave(&cache->lock);
    SlabMagazine* mag = &cache->cls[cls];
    if (__builtin_expect(mag->count > 0U, 1)) {
        void* obj = mag->objs[--mag->count];
        size_t obj_size = (size_t)1U << (cls + 4U);
        cache->live_bytes_delta += (int64_t)obj_size;
        spinlock_release(&cache->lock);
        spinlock_irq_restore(flags);

        SlabPage* slab = (SlabPage*)((uintptr_t)obj & ~((uintptr_t)PAGE_SIZE - 1U));
        uint32_t slot = (uint32_t)(((uintptr_t)obj
                                    - ((uintptr_t)slab + SLAB_HEADER_SIZE))
                                   >> (cls + 4U));
        __atomic_fetch_or(&slab->alloc_bitmap[slot >> 5],
                          1U << (slot & 31U), __ATOMIC_RELEASE);
        zero_payload_words(obj, obj_size);
        return obj;
    }
    spinlock_release(&cache->lock);
    spinlock_irq_restore(flags);
    return slab_alloc_refill_slow(cls);
}

static __attribute__((noinline)) void slab_free_flush_slow(uint32_t cls, void* extra_obj) {
    void* flush_buf[SLAB_MAG_MAX];
    uint32_t flush_count = 0U;
    uint32_t cap = slab_mag_capacity(cls);
    uint32_t target_keep = cap / 2U;
    size_t obj_size = (size_t)1U << (cls + 4U);

    uint32_t cpu = slab_current_cpu_index();
    CpuSlabCache* cache = &g_cpu_slabs[cpu];
    uint64_t flags = spinlock_acquire_irqsave(&cache->lock);
    cache->live_bytes_delta -= (int64_t)obj_size;
    SlabMagazine* mag = &cache->cls[cls];
    if (mag->count < cap) {
        mag->objs[mag->count++] = extra_obj;
        spinlock_release(&cache->lock);
        spinlock_irq_restore(flags);
        return;
    }
    flush_buf[flush_count++] = extra_obj;
    while (mag->count > target_keep && flush_count < SLAB_MAG_MAX) {
        flush_buf[flush_count++] = mag->objs[--mag->count];
    }
    spinlock_release(&cache->lock);
    spinlock_irq_restore(flags);

    slab_return_batch_to_class(cls, flush_buf, flush_count);
}

// Returns 1 if ptr belonged to a slab page (freed or rejected), 0 if not a slab page.
static int slab_try_free(void* ptr) {
    if (__builtin_expect(__atomic_load_n(&g_slab_enabled, __ATOMIC_ACQUIRE) == 0U, 0)) {
        return 0;
    }
    uintptr_t addr = (uintptr_t)ptr;
    uintptr_t page_va = addr & ~((uintptr_t)PAGE_SIZE - 1U);
    uintptr_t page_pa = kernel_to_physical((const void*)page_va);
    if (page_pa == 0 || pmm_frame_kind(page_pa) != PMM_FRAME_SLAB) {
        return 0;
    }
    SlabPage* slab = (SlabPage*)page_va;
    if (__atomic_load_n(&slab->magic, __ATOMIC_ACQUIRE) != SLAB_PAGE_MAGIC) {
        return 0;
    }

    uint32_t cls = slab->class_idx;
    if (cls >= SLAB_NUM_CLASSES || addr < page_va + SLAB_HEADER_SIZE) {
        __atomic_fetch_add(&g_heap_rejected.rejected_frees, 1U, __ATOMIC_RELAXED);
        LOG_WARN0("kfree: rejected malformed slab pointer\n");
        return 1;
    }
    size_t obj_size = (size_t)1U << (cls + 4U);
    size_t rel = (size_t)(addr - (page_va + SLAB_HEADER_SIZE));
    if ((rel & (obj_size - 1U)) != 0U) {
        __atomic_fetch_add(&g_heap_rejected.rejected_frees, 1U, __ATOMIC_RELAXED);
        LOG_WARN0("kfree: rejected interior slab pointer\n");
        return 1;
    }
    uint32_t slot = (uint32_t)(rel >> (cls + 4U));
    if (slot >= slab->capacity) {
        __atomic_fetch_add(&g_heap_rejected.rejected_frees, 1U, __ATOMIC_RELAXED);
        LOG_WARN0("kfree: rejected out-of-range slab slot\n");
        return 1;
    }

    uint32_t bit = 1U << (slot & 31U);
    uint32_t prev = __atomic_fetch_and(&slab->alloc_bitmap[slot >> 5],
                                       ~bit, __ATOMIC_ACQ_REL);
    if ((prev & bit) == 0U) {
        __atomic_fetch_add(&g_heap_rejected.rejected_frees, 1U, __ATOMIC_RELAXED);
        LOG_WARN0("kfree: rejected double free of slab object\n");
        return 1;
    }

    uint32_t cap = slab_mag_capacity(cls);
    uint32_t cpu = slab_current_cpu_index();
    CpuSlabCache* cache = &g_cpu_slabs[cpu];
    uint64_t flags = spinlock_acquire_irqsave(&cache->lock);
    SlabMagazine* mag = &cache->cls[cls];
    if (__builtin_expect(mag->count < cap, 1)) {
        mag->objs[mag->count++] = ptr;
        cache->live_bytes_delta -= (int64_t)obj_size;
        spinlock_release(&cache->lock);
        spinlock_irq_restore(flags);
        return 1;
    }
    spinlock_release(&cache->lock);
    spinlock_irq_restore(flags);

    slab_free_flush_slow(cls, ptr);
    return 1;
}

static size_t slab_get_used_bytes(void) {
    if (__atomic_load_n(&g_slab_enabled, __ATOMIC_ACQUIRE) == 0U) return 0;
    int64_t sum = 0;
    for (uint32_t cpu = 0; cpu < MAX_CPUS; cpu++) {
        uint64_t flags = spinlock_acquire_irqsave(&g_cpu_slabs[cpu].lock);
        sum += g_cpu_slabs[cpu].live_bytes_delta;
        spinlock_release(&g_cpu_slabs[cpu].lock);
        spinlock_irq_restore(flags);
    }
    return sum > 0 ? (size_t)sum : 0U;
}

static size_t slab_get_total_bytes(void) {
    if (__atomic_load_n(&g_slab_enabled, __ATOMIC_ACQUIRE) == 0U) return 0;
    size_t pages = 0;
    for (uint32_t c = 0; c < SLAB_NUM_CLASSES; c++) {
        uint64_t flags = spinlock_acquire_irqsave(&g_slab_classes[c].lock);
        pages += g_slab_classes[c].slab_pages;
        spinlock_release(&g_slab_classes[c].lock);
        spinlock_irq_restore(flags);
    }
    return pages * PAGE_SIZE;
}

#endif // !NEVA_HOST_TEST

// ============================================================================
// Segregated Free-List HeapRegion Helpers
// ============================================================================

static inline uint32_t heap_bin_for_size(size_t total) {
    if (total <= 256U) {
        size_t idx = (total > MIN_BLOCK) ? ((total - MIN_BLOCK) >> 4) : 0U;
        return (uint32_t)(idx < HEAP_EXACT_BINS ? idx : (HEAP_EXACT_BINS - 1U));
    }
    // Logarithmic bins above 256 B:
    //   257..512 -> 14, 513..1024 -> 15, ..., >131072 -> 23
    unsigned bits = (unsigned)(sizeof(unsigned long long) * 8U
                               - (unsigned)__builtin_clzll((unsigned long long)(total - 1U)));
    uint32_t bin = (bits >= 9U) ? (HEAP_EXACT_BINS + (bits - 9U)) : HEAP_EXACT_BINS;
    return bin < HEAP_NUM_BINS ? bin : (HEAP_NUM_BINS - 1U);
}

static int allocation_size(size_t requested, size_t* total_out) {
    if (requested == 0 || requested > UINT32_MAX - HEADER_SIZE - (ALIGNMENT - 1)) {
        return -1;
    }

    size_t total = (requested + HEADER_SIZE + ALIGNMENT - 1) & ~(ALIGNMENT - 1);
    if (total < MIN_BLOCK) total = MIN_BLOCK;
    *total_out = total;
    return 0;
}

static int block_state_valid(uint32_t state) {
    return state == BLOCK_STATE_ALLOCATED || state == BLOCK_STATE_FREE;
}

static int region_is_vacant(const HeapRegion* reg) {
    return reg->base == NULL && reg->size == 0 && reg->used == 0 && reg->pmm_order < 0;
}

static int region_descriptor_valid(const HeapRegion* reg) {
    uintptr_t base = (uintptr_t)reg->base;
    return reg->base != NULL
        && (base & (ALIGNMENT - 1)) == 0
        && (reg->size & (ALIGNMENT - 1)) == 0
        && reg->size <= UINTPTR_MAX - base
        && reg->used <= reg->size
        && (reg->used & (ALIGNMENT - 1)) == 0;
}

static int block_valid(const HeapRegion* reg, size_t offset,
                       const BlockHeader* hdr) {
    size_t size = hdr->size;
    if (offset >= reg->used) return 0;
    if (size < MIN_BLOCK || (size & (ALIGNMENT - 1)) != 0
        || size > reg->used - offset || !block_state_valid(hdr->state)
        || hdr->guard != BLOCK_GUARD) {
        return 0;
    }
    if (hdr->state == BLOCK_STATE_FREE) {
        return hdr->owner == NULL && hdr->owner_next == NULL;
    }
    return hdr->owner != NULL || hdr->owner_next == NULL;
}

static inline FreeLinks* free_links(BlockHeader* hdr) {
    return (FreeLinks*)((uint8_t*)hdr + HEADER_SIZE);
}

static void free_list_insert_locked(HeapRegion* reg, BlockHeader* hdr) {
    uint32_t bin = heap_bin_for_size(hdr->size);
    FreeLinks* links = free_links(hdr);
    links->prev = NULL;
    links->next = reg->free_bins[bin];
    if (reg->free_bins[bin]) {
        free_links(reg->free_bins[bin])->prev = hdr;
    }
    reg->free_bins[bin] = hdr;
    reg->free_bin_mask |= (1U << bin);
}

static void free_list_remove_locked(HeapRegion* reg, BlockHeader* hdr) {
    uint32_t bin = heap_bin_for_size(hdr->size);
    FreeLinks* links = free_links(hdr);
    if (links->prev) {
        free_links(links->prev)->next = links->next;
    } else {
        reg->free_bins[bin] = links->next;
    }
    if (links->next) {
        free_links(links->next)->prev = links->prev;
    }
    if (!reg->free_bins[bin]) {
        reg->free_bin_mask &= ~(1U << bin);
    }
    links->prev = NULL;
    links->next = NULL;
}

static void region_clear_bins_locked(HeapRegion* reg) {
    reg->free_bin_mask = 0U;
    for (uint32_t b = 0; b < HEAP_NUM_BINS; b++) {
        reg->free_bins[b] = NULL;
    }
}

static int region_layout_valid(const HeapRegion* reg) {
    if (!region_descriptor_valid(reg)) return 0;

    size_t offset = 0;
    uint32_t expected_prev_size = 0;
    int previous_free = 0;
    size_t free_count = 0;
    while (offset < reg->used) {
        BlockHeader* hdr = (BlockHeader*)(reg->base + offset);
        if (!block_valid(reg, offset, hdr)
            || hdr->prev_size != expected_prev_size) {
            return 0;
        }
        int current_free = hdr->state == BLOCK_STATE_FREE;
        if (previous_free && current_free) return 0;
        if (current_free) free_count++;
        previous_free = current_free;
        expected_prev_size = hdr->size;
        offset += hdr->size;
    }
    if (offset != reg->used || expected_prev_size != reg->last_block_size) {
        return 0;
    }

    size_t listed_free = 0;
    size_t max_nodes = reg->used / MIN_BLOCK + 1U;
    for (uint32_t b = 0; b < HEAP_NUM_BINS; b++) {
        BlockHeader* node = reg->free_bins[b];
        int has_bit = (reg->free_bin_mask & (1U << b)) != 0U;
        if ((node != NULL) != has_bit) return 0;
        BlockHeader* prev_node = NULL;
        while (node && listed_free < max_nodes) {
            uintptr_t addr = (uintptr_t)node;
            uintptr_t base = (uintptr_t)reg->base;
            if (addr < base || addr >= base + reg->used
                || ((addr - base) & (ALIGNMENT - 1)) != 0) {
                return 0;
            }
            size_t node_offset = (size_t)(addr - base);
            if (!block_valid(reg, node_offset, node)
                || node->state != BLOCK_STATE_FREE
                || heap_bin_for_size(node->size) != b) {
                return 0;
            }
            const FreeLinks* links = (const FreeLinks*)((const uint8_t*)node + HEADER_SIZE);
            if (links->prev != prev_node) return 0;
            listed_free++;
            prev_node = node;
            node = links->next;
        }
        if (node != NULL) return 0;
    }
    return listed_free == free_count;
}

// ============================================================================
// Early init — called before any kmalloc use
// ============================================================================

void kmalloc_early_init(void) {
    spinlock_init(&g_heap_lock);
#ifndef NEVA_HOST_TEST
    __atomic_store_n(&g_slab_enabled, 0U, __ATOMIC_RELEASE);
#endif
    heap_regions[0].base = bootstrap_heap;
    heap_regions[0].size = BOOTSTRAP_HEAP_SIZE;
    heap_regions[0].used = 0;
    heap_regions[0].pmm_order = -1;  // BSS, not from PMM
    heap_regions[0].last_block_size = 0;
    region_clear_bins_locked(&heap_regions[0]);
    heap_region_count = 1;
    __atomic_store_n(&g_heap_rejected.rejected_frees, 0U, __ATOMIC_RELEASE);
}

// ============================================================================
// Dynamic init — call after pmm_init + mmu_init
// ============================================================================

void kmalloc_init_dynamic(void) {
    if (heap_region_count >= MAX_HEAP_REGIONS) {
        LOG_WARN0("kmalloc: no slot for dynamic heap\n");
        return;
    }

    uintptr_t pages = 0;
    int order = HEAP_INIT_ORDER;

    for (; order >= 0; order--) {
        pages = pmm_alloc_pages(order);
        if (pages) break;
    }
    if (!pages) {
        LOG_WARN0("kmalloc: dynamic heap init failed, bootstrap only\n");
        return;
    }

    int slot = heap_region_count;

    heap_regions[slot].base = physical_to_kernel(pages);
    heap_regions[slot].size = (size_t)(1 << order) * PAGE_SIZE;
    heap_regions[slot].used = 0;
    heap_regions[slot].pmm_order = order;
    heap_regions[slot].last_block_size = 0;
    region_clear_bins_locked(&heap_regions[slot]);
    heap_region_count++;

    LOG_INFO_U("kmalloc: dynamic heap bytes=", heap_regions[slot].size);

    {
        volatile uint8_t* test = (volatile uint8_t*)heap_regions[slot].base;
        test[0] = 0xAA;
        test[4095] = 0x55;
        if (test[0] != 0xAA || test[4095] != 0x55) {
            LOG_ERROR0("kmalloc: dynamic heap self-test FAILED!\n");
        }
    }

#ifndef NEVA_HOST_TEST
    slab_init_system();
#endif
}

static int find_vacant_region_slot_locked(void) {
    for (int r = 1; r < heap_region_count; r++) {
        if (region_is_vacant(&heap_regions[r])) return r;
    }
    if (heap_region_count < MAX_HEAP_REGIONS) return heap_region_count;
    return -1;
}

// Grow the heap by allocating a new PMM region outside g_heap_lock to avoid
// nesting g_pmm_lock under g_heap_lock.
static __attribute__((noinline)) void* kmalloc_grow_slow(size_t total,
                                                         size_t requested) {
    if (total > SIZE_MAX - (PAGE_SIZE - 1U)) return NULL;
    size_t needed_pages = (total + PAGE_SIZE - 1U) / PAGE_SIZE;
    if (needed_pages == 0 || needed_pages > ((size_t)1 << BUDDY_MAX_ORDER)) {
        return NULL;
    }

    int required_order = 0;
    while (((size_t)1 << required_order) < needed_pages) required_order++;
    int order = required_order > HEAP_GROW_ORDER ? required_order : HEAP_GROW_ORDER;

    uintptr_t pages = 0;
    for (int try = order; try >= required_order; try--) {
        pages = pmm_alloc_pages(try);
        if (pages) {
            order = try;
            break;
        }
    }
    if (!pages) {
        LOG_WARN_U("kmalloc failed, heap exhausted, bytes=", requested);
        return NULL;
    }

    uint64_t flags = spinlock_acquire_irqsave(&g_heap_lock);
    int slot = find_vacant_region_slot_locked();
    if (slot < 0) {
        spinlock_release(&g_heap_lock);
        spinlock_irq_restore(flags);
#ifndef NEVA_HOST_TEST
        pmm_free_pages(pages, order);
#endif
        LOG_WARN_U("kmalloc failed, heap regions exhausted, bytes=", requested);
        return NULL;
    }

    HeapRegion* reg = &heap_regions[slot];
    reg->base = physical_to_kernel(pages);
    reg->size = (size_t)(1 << order) * PAGE_SIZE;
    reg->used = total;
    reg->pmm_order = order;
    reg->last_block_size = (uint32_t)total;
    region_clear_bins_locked(reg);
    if (slot == heap_region_count) heap_region_count++;

    BlockHeader* hdr = (BlockHeader*)reg->base;
    hdr->size = (uint32_t)total;
    hdr->state = BLOCK_STATE_ALLOCATED;
    hdr->guard = BLOCK_GUARD;
    hdr->owner_next = NULL;
    hdr->owner = NULL;
    hdr->prev_size = 0;
    hdr->owner_prev_ref = 0;

    void* ptr = (uint8_t*)hdr + HEADER_SIZE;
    size_t payload_size = total - HEADER_SIZE;
    spinlock_release(&g_heap_lock);
    spinlock_irq_restore(flags);
    zero_payload_words(ptr, payload_size);
    return ptr;
}

static __attribute__((noinline)) void* kmalloc_region_alloc(size_t size) {
    size_t total = 0;
    if (__builtin_expect(allocation_size(size, &total) < 0, 0)) {
        LOG_WARN0("kmalloc: rejected overflowing allocation size\n");
        return NULL;
    }
    uint32_t min_bin = heap_bin_for_size(total);
    uint64_t flags = spinlock_acquire_irqsave(&g_heap_lock);

    // Pass 1: O(1) segregated-bin search across non-vacant regions.
    for (int r = 0; r < heap_region_count; r++) {
        HeapRegion* reg = &heap_regions[r];
        if (region_is_vacant(reg)) continue;
        if (!region_descriptor_valid(reg)) goto corrupt;

        uint32_t avail_mask = reg->free_bin_mask & (~0U << min_bin);
        if (avail_mask == 0U) continue;

        uintptr_t base = (uintptr_t)reg->base;
        BlockHeader* chosen = NULL;
        if ((avail_mask & (1U << min_bin)) != 0U) {
            BlockHeader* hdr = reg->free_bins[min_bin];
            while (hdr) {
                uintptr_t addr = (uintptr_t)hdr;
                if (addr < base || addr >= base + reg->used
                    || ((addr - base) & (ALIGNMENT - 1)) != 0) {
                    goto corrupt;
                }
                size_t offset = (size_t)(addr - base);
                if (!block_valid(reg, offset, hdr)
                    || hdr->state != BLOCK_STATE_FREE) {
                    goto corrupt;
                }
                if (hdr->size >= total) {
                    chosen = hdr;
                    break;
                }
                hdr = free_links(hdr)->next;
            }
        }
        if (!chosen) {
            uint32_t larger_mask = (min_bin + 1U < HEAP_NUM_BINS)
                ? (avail_mask & (~0U << (min_bin + 1U))) : 0U;
            if (larger_mask != 0U) {
                uint32_t b = (uint32_t)__builtin_ctz(larger_mask);
                BlockHeader* hdr = reg->free_bins[b];
                if (hdr) {
                    uintptr_t addr = (uintptr_t)hdr;
                    if (addr < base || addr >= base + reg->used
                        || ((addr - base) & (ALIGNMENT - 1)) != 0) {
                        goto corrupt;
                    }
                    size_t offset = (size_t)(addr - base);
                    if (!block_valid(reg, offset, hdr)
                        || hdr->state != BLOCK_STATE_FREE
                        || hdr->size < total) {
                        goto corrupt;
                    }
                    chosen = hdr;
                }
            }
        }

        if (chosen) {
            size_t offset = (size_t)((uintptr_t)chosen - base);
            free_list_remove_locked(reg, chosen);
            if (chosen->size - total >= MIN_BLOCK) {
                BlockHeader* rem = (BlockHeader*)(reg->base + offset + total);
                rem->size = (uint32_t)(chosen->size - total);
                rem->state = BLOCK_STATE_FREE;
                rem->guard = BLOCK_GUARD;
                rem->owner_next = NULL;
                rem->owner = NULL;
                rem->prev_size = (uint32_t)total;
                rem->owner_prev_ref = 0;
                chosen->size = (uint32_t)total;

                size_t rem_end = offset + total + rem->size;
                if (rem_end < reg->used) {
                    BlockHeader* after = (BlockHeader*)(reg->base + rem_end);
                    if (!block_valid(reg, rem_end, after)) goto corrupt;
                    after->prev_size = rem->size;
                } else {
                    reg->last_block_size = rem->size;
                }
                free_list_insert_locked(reg, rem);
            }
            chosen->state = BLOCK_STATE_ALLOCATED;
            chosen->guard = BLOCK_GUARD;
            chosen->owner_next = NULL;
            chosen->owner = NULL;
            chosen->owner_prev_ref = 0;

            void* ptr = (uint8_t*)chosen + HEADER_SIZE;
            size_t payload_size = chosen->size - HEADER_SIZE;
            spinlock_release(&g_heap_lock);
            spinlock_irq_restore(flags);
            zero_payload_words(ptr, payload_size);
            return ptr;
        }
    }

    // Pass 2: Bump allocator — find a region with space at the end.
    for (int r = 0; r < heap_region_count; r++) {
        HeapRegion* reg = &heap_regions[r];
        if (region_is_vacant(reg)) continue;
        if (total <= reg->size - reg->used) {
            BlockHeader* hdr = (BlockHeader*)(reg->base + reg->used);
            hdr->size = (uint32_t)total;
            hdr->state = BLOCK_STATE_ALLOCATED;
            hdr->guard = BLOCK_GUARD;
            hdr->owner_next = NULL;
            hdr->owner = NULL;
            hdr->prev_size = reg->last_block_size;
            hdr->owner_prev_ref = 0;
            reg->used += total;
            reg->last_block_size = (uint32_t)total;

            void* ptr = (uint8_t*)hdr + HEADER_SIZE;
            size_t payload_size = total - HEADER_SIZE;
            spinlock_release(&g_heap_lock);
            spinlock_irq_restore(flags);
            zero_payload_words(ptr, payload_size);
            return ptr;
        }
    }

    int has_slot = (find_vacant_region_slot_locked() >= 0);
    spinlock_release(&g_heap_lock);
    spinlock_irq_restore(flags);

    if (has_slot) {
        return kmalloc_grow_slow(total, size);
    }
    LOG_WARN_U("kmalloc failed, heap exhausted, bytes=", size);
    return NULL;

corrupt:
    spinlock_release(&g_heap_lock);
    spinlock_irq_restore(flags);
    LOG_ERROR0("kmalloc: heap metadata corruption detected\n");
    return NULL;
}

// ============================================================================
// kmalloc — allocate zeroed, 16-byte aligned memory
// ============================================================================

void* kmalloc(size_t size) {
    if (__builtin_expect(size == 0, 0)) return NULL;

#ifndef NEVA_HOST_TEST
    if (__builtin_expect(
            size <= SLAB_MAX_SIZE
            && __atomic_load_n(&g_slab_enabled, __ATOMIC_ACQUIRE) != 0U,
            1)) {
        void* obj = slab_alloc(size);
        if (__builtin_expect(obj != NULL, 1)) return obj;
    }
#endif

    return kmalloc_region_alloc(size);
}

// ============================================================================
// kfree — free a previously allocated block and coalesce neighbors
// ============================================================================

static int validate_block_neighbors_locked(const HeapRegion* reg, size_t offset,
                                           const BlockHeader* hdr,
                                           BlockHeader** previous_out) {
    if (!block_valid(reg, offset, hdr)) return 0;

    BlockHeader* previous = NULL;
    if (offset == 0) {
        if (hdr->prev_size != 0) return 0;
    } else {
        if (hdr->prev_size < MIN_BLOCK
            || (hdr->prev_size & (ALIGNMENT - 1)) != 0
            || hdr->prev_size > offset) {
            return 0;
        }
        size_t prev_off = offset - hdr->prev_size;
        previous = (BlockHeader*)(reg->base + prev_off);
        if (!block_valid(reg, prev_off, previous)
            || previous->size != hdr->prev_size) {
            return 0;
        }
    }

    size_t next_off = offset + hdr->size;
    if (next_off == reg->used) {
        if (reg->last_block_size != hdr->size) return 0;
    } else {
        const BlockHeader* next = (const BlockHeader*)(reg->base + next_off);
        if (!block_valid(reg, next_off, next)
            || next->prev_size != hdr->size) {
            return 0;
        }
    }

    *previous_out = previous;
    return 1;
}

static BlockHeader* find_block_locked(void* ptr, HeapRegion** region_out,
                                      BlockHeader** previous_out) {
    uintptr_t address = (uintptr_t)ptr;
    if ((address & (ALIGNMENT - 1)) != 0) return NULL;

    for (int r = 0; r < heap_region_count; r++) {
        HeapRegion* reg = &heap_regions[r];
        if (region_is_vacant(reg)) continue;
        if (!region_descriptor_valid(reg)) return NULL;

        uintptr_t base = (uintptr_t)reg->base;
        if (address < base + HEADER_SIZE || address >= base + reg->used) continue;

        size_t offset = (size_t)(address - HEADER_SIZE - base);
        if ((offset & (ALIGNMENT - 1)) != 0 || offset >= reg->used) return NULL;
        BlockHeader* hdr = (BlockHeader*)(reg->base + offset);
        BlockHeader* previous = NULL;
        if (!validate_block_neighbors_locked(reg, offset, hdr, &previous)) {
            return NULL;
        }
        *region_out = reg;
        *previous_out = previous;
        return hdr;
    }
    return NULL;
}

static BlockHeader* find_header_locked(BlockHeader* candidate,
                                       HeapRegion** region_out,
                                       BlockHeader** previous_out) {
    uintptr_t address = (uintptr_t)candidate;
    if ((address & (ALIGNMENT - 1)) != 0) return NULL;

    for (int r = 0; r < heap_region_count; r++) {
        HeapRegion* reg = &heap_regions[r];
        if (region_is_vacant(reg)) continue;
        if (!region_descriptor_valid(reg)) return NULL;

        uintptr_t base = (uintptr_t)reg->base;
        if (address < base || address >= base + reg->used) continue;

        size_t offset = (size_t)(address - base);
        if ((offset & (ALIGNMENT - 1)) != 0) return NULL;
        BlockHeader* previous = NULL;
        if (!validate_block_neighbors_locked(reg, offset, candidate, &previous)) {
            return NULL;
        }
        *region_out = reg;
        *previous_out = previous;
        return candidate;
    }
    return NULL;
}

static int owner_header_valid(const BlockHeader* hdr, const NevaThread* owner) {
    return hdr && hdr->state == BLOCK_STATE_ALLOCATED
        && hdr->size >= HEADER_SIZE + offsetof(NevaThread, owned_allocs)
            + sizeof(owner->owned_allocs);
}

static int owner_allocation_valid_locked(NevaThread* owner) {
    HeapRegion* reg = NULL;
    BlockHeader* previous = NULL;
    BlockHeader* hdr = find_block_locked(owner, &reg, &previous);
    (void)reg;
    (void)previous;
    return owner_header_valid(hdr, owner);
}

static size_t owned_list_limit_locked(void) {
    size_t limit = 0;
    for (int r = 0; r < heap_region_count; r++) {
        if (!region_is_vacant(&heap_regions[r])) {
            limit += heap_regions[r].used / MIN_BLOCK + 1;
        }
    }
    return limit;
}

static uint32_t owner_ref_encode_locked(const HeapRegion* reg,
                                        const BlockHeader* hdr) {
    int r = (int)(reg - heap_regions);
    size_t offset = (size_t)((const uint8_t*)hdr - reg->base);
    return (((uint32_t)(r + 1)) << 25) | (uint32_t)((offset >> 4) & OWNER_REF_OFFSET_MASK);
}

static BlockHeader* owner_ref_decode_locked(uint32_t ref) {
    uint32_t r1 = ref >> 25;
    if (r1 == 0 || (int)(r1 - 1U) >= heap_region_count) return NULL;
    HeapRegion* reg = &heap_regions[r1 - 1U];
    if (region_is_vacant(reg) || !region_descriptor_valid(reg)) return NULL;
    size_t offset = (size_t)(ref & OWNER_REF_OFFSET_MASK) << 4;
    if (offset >= reg->used) return NULL;
    BlockHeader* candidate = (BlockHeader*)(reg->base + offset);
    BlockHeader* prev = NULL;
    if (!validate_block_neighbors_locked(reg, offset, candidate, &prev)) {
        return NULL;
    }
    return candidate;
}

static int owner_unlink_locked(HeapRegion* reg, BlockHeader* hdr) {
    NevaThread* owner = hdr->owner;
    if (!owner) {
        return (hdr->owner_next == NULL && hdr->owner_prev_ref == 0) ? 0 : -1;
    }
    if (!owner_allocation_valid_locked(owner)) return -1;

    // The owner object contains the list head. Freeing it individually while
    // other entries remain would strand their owner back-references.
    if ((uint8_t*)hdr + HEADER_SIZE == (uint8_t*)owner
        && (owner->owned_allocs != hdr || hdr->owner_next != NULL)) {
        return -1;
    }

    uint32_t self_ref = owner_ref_encode_locked(reg, hdr);
    BlockHeader* next_owned = hdr->owner_next;
    if (next_owned) {
        HeapRegion* next_reg = NULL;
        BlockHeader* next_phys = NULL;
        next_owned = find_header_locked(next_owned, &next_reg, &next_phys);
        (void)next_reg;
        (void)next_phys;
        if (!next_owned || next_owned->state != BLOCK_STATE_ALLOCATED
            || next_owned->owner != owner
            || next_owned->owner_prev_ref != self_ref) {
            return -1;
        }
    }

    if (hdr->owner_prev_ref == 0) {
        if ((BlockHeader*)owner->owned_allocs != hdr) return -1;
        owner->owned_allocs = next_owned;
        if (next_owned) next_owned->owner_prev_ref = 0;
    } else {
        BlockHeader* prev_owned = owner_ref_decode_locked(hdr->owner_prev_ref);
        if (!prev_owned || prev_owned->state != BLOCK_STATE_ALLOCATED
            || prev_owned->owner != owner
            || prev_owned->owner_next != hdr) {
            return -1;
        }
        prev_owned->owner_next = next_owned;
        if (next_owned) next_owned->owner_prev_ref = hdr->owner_prev_ref;
    }

    hdr->owner = NULL;
    hdr->owner_next = NULL;
    hdr->owner_prev_ref = 0;
    return 0;
}

static int owner_link_valid_locked(BlockHeader* target) {
    NevaThread* owner = target->owner;
    if (!owner) return target->owner_next == NULL && target->owner_prev_ref == 0;
    if (!owner_allocation_valid_locked(owner)) return 0;

    BlockHeader* current = (BlockHeader*)owner->owned_allocs;
    uint32_t expected_prev_ref = 0;
    size_t limit = owned_list_limit_locked();
    size_t visited = 0;
    int matches = 0;
    while (current && visited++ < limit) {
        HeapRegion* reg = NULL;
        BlockHeader* previous = NULL;
        current = find_header_locked(current, &reg, &previous);
        (void)previous;
        if (!current || current->state != BLOCK_STATE_ALLOCATED
            || current->owner != owner
            || current->owner_prev_ref != expected_prev_ref) {
            return 0;
        }
        if (current == target) matches++;
        expected_prev_ref = owner_ref_encode_locked(reg, current);
        current = current->owner_next;
    }
    return current == NULL && matches == 1;
}

typedef struct {
    uintptr_t paddr;
    int order;
} ReclaimedRegion;

static void free_block_locked(HeapRegion* reg, BlockHeader* hdr,
                              BlockHeader* previous,
                              ReclaimedRegion* reclaimed_out) {
    size_t offset = (size_t)((uint8_t*)hdr - reg->base);
    hdr->state = BLOCK_STATE_FREE;
    hdr->guard = BLOCK_GUARD;
    hdr->owner = NULL;
    hdr->owner_next = NULL;
    hdr->owner_prev_ref = 0;

    size_t next_offset = offset + hdr->size;
    if (next_offset < reg->used) {
        BlockHeader* next = (BlockHeader*)(reg->base + next_offset);
        if (next->state == BLOCK_STATE_FREE) {
            free_list_remove_locked(reg, next);
            hdr->size += next->size;
        }
    }

    BlockHeader* coalesced = hdr;
    if (previous && previous->state == BLOCK_STATE_FREE) {
        free_list_remove_locked(reg, previous);
        previous->size += hdr->size;
        coalesced = previous;
    }

    size_t coalesced_end = (size_t)((uint8_t*)coalesced - reg->base)
        + coalesced->size;
    if (coalesced_end < reg->used) {
        BlockHeader* after = (BlockHeader*)(reg->base + coalesced_end);
        after->prev_size = coalesced->size;
        free_list_insert_locked(reg, coalesced);
        return;
    }

    // Tail block coalesced up to reg->used: check if entire region is empty.
    if ((uint8_t*)coalesced == reg->base && coalesced->size == reg->used) {
        reg->used = 0;
        reg->last_block_size = 0;
        region_clear_bins_locked(reg);
#ifndef NEVA_HOST_TEST
        int r = (int)(reg - heap_regions);
        if (r > 1 && reg->pmm_order >= 0 && reclaimed_out && reclaimed_out->paddr == 0) {
            reclaimed_out->paddr = kernel_to_physical(reg->base);
            reclaimed_out->order = reg->pmm_order;
            reg->base = NULL;
            reg->size = 0;
            reg->pmm_order = -1;
            while (heap_region_count > 1
                   && region_is_vacant(&heap_regions[heap_region_count - 1])) {
                heap_region_count--;
            }
        }
#else
        (void)reclaimed_out;
#endif
        return;
    }

    reg->last_block_size = coalesced->size;
    free_list_insert_locked(reg, coalesced);
}

static __attribute__((noinline)) void kfree_region_slow(void* ptr) {
    ReclaimedRegion reclaimed = { 0, -1 };
    uint64_t flags = spinlock_acquire_irqsave(&g_heap_lock);
    HeapRegion* reg = NULL;
    BlockHeader* previous = NULL;
    BlockHeader* hdr = find_block_locked(ptr, &reg, &previous);
    if (!hdr || hdr->state != BLOCK_STATE_ALLOCATED
        || owner_unlink_locked(reg, hdr) < 0) {
        __atomic_fetch_add(&g_heap_rejected.rejected_frees, 1U, __ATOMIC_RELAXED);
        spinlock_release(&g_heap_lock);
        spinlock_irq_restore(flags);
        LOG_WARN0("kfree: rejected invalid pointer or block state\n");
        return;
    }

    free_block_locked(reg, hdr, previous, &reclaimed);

    spinlock_release(&g_heap_lock);
    spinlock_irq_restore(flags);

#ifndef NEVA_HOST_TEST
    if (reclaimed.paddr != 0 && reclaimed.order >= 0) {
        pmm_free_pages(reclaimed.paddr, reclaimed.order);
    }
#endif
}

void kfree(void* ptr) {
    if (__builtin_expect(!ptr, 0)) return;
    if (__builtin_expect(((uintptr_t)ptr & (ALIGNMENT - 1U)) != 0U, 0)) {
        __atomic_fetch_add(&g_heap_rejected.rejected_frees, 1U, __ATOMIC_RELAXED);
        LOG_WARN0("kfree: rejected unaligned pointer\n");
        return;
    }

#ifndef NEVA_HOST_TEST
    if (__builtin_expect(slab_try_free(ptr) != 0, 1)) return;
#endif

    kfree_region_slow(ptr);
}

// ============================================================================
// Diagnostics
// ============================================================================

void kfree_all(void) {
    uint64_t flags = spinlock_acquire_irqsave(&g_heap_lock);
    for (int r = 0; r < heap_region_count; r++) {
        if (region_is_vacant(&heap_regions[r])) continue;
        heap_regions[r].used = 0;
        heap_regions[r].last_block_size = 0;
        region_clear_bins_locked(&heap_regions[r]);
    }
    spinlock_release(&g_heap_lock);
    spinlock_irq_restore(flags);
}

size_t kmalloc_get_used(void) {
    uint64_t flags = spinlock_acquire_irqsave(&g_heap_lock);
    size_t total = 0;
    for (int r = 0; r < heap_region_count; r++) {
        if (region_is_vacant(&heap_regions[r])) continue;
        size_t offset = 0;
        while (offset < heap_regions[r].used) {
            BlockHeader* hdr = (BlockHeader*)(heap_regions[r].base + offset);
            if (!block_valid(&heap_regions[r], offset, hdr)) {
                total = 0;
                break;
            }
            if (hdr->state == BLOCK_STATE_ALLOCATED) total += hdr->size;
            offset += hdr->size;
        }
    }
    spinlock_release(&g_heap_lock);
    spinlock_irq_restore(flags);
#ifndef NEVA_HOST_TEST
    total += slab_get_used_bytes();
#endif
    return total;
}

size_t kmalloc_get_size(void) {
    uint64_t flags = spinlock_acquire_irqsave(&g_heap_lock);
    size_t total = 0;
    for (int r = 0; r < heap_region_count; r++) {
        if (!region_is_vacant(&heap_regions[r])) {
            total += heap_regions[r].size;
        }
    }
    spinlock_release(&g_heap_lock);
    spinlock_irq_restore(flags);
#ifndef NEVA_HOST_TEST
    total += slab_get_total_bytes();
#endif
    return total;
}

int kmalloc_check_invariants(void) {
    uint64_t flags = spinlock_acquire_irqsave(&g_heap_lock);
    int valid = heap_region_count > 0 && heap_region_count <= MAX_HEAP_REGIONS
        && !region_is_vacant(&heap_regions[0]);

    for (int r = 0; valid && r < heap_region_count; r++) {
        if (region_is_vacant(&heap_regions[r])) continue;
        valid = region_layout_valid(&heap_regions[r]);
        uintptr_t start = (uintptr_t)heap_regions[r].base;
        uintptr_t end = start + heap_regions[r].size;
        for (int other = 0; valid && other < r; other++) {
            if (region_is_vacant(&heap_regions[other])) continue;
            uintptr_t other_start = (uintptr_t)heap_regions[other].base;
            uintptr_t other_end = other_start + heap_regions[other].size;
            if (start < other_end && other_start < end) valid = 0;
        }

        size_t offset = 0;
        while (valid && offset < heap_regions[r].used) {
            BlockHeader* hdr = (BlockHeader*)(heap_regions[r].base + offset);
            if (hdr->state == BLOCK_STATE_ALLOCATED
                && !owner_link_valid_locked(hdr)) {
                valid = 0;
                break;
            }
            offset += hdr->size;
        }
    }

    spinlock_release(&g_heap_lock);
    spinlock_irq_restore(flags);
    return valid ? 0 : -1;
}

size_t kmalloc_rejected_free_count(void) {
    return __atomic_load_n(&g_heap_rejected.rejected_frees, __ATOMIC_ACQUIRE);
}

// ============================================================================
// Per-Thread Memory Ownership Tracking
// ============================================================================

// Link an existing allocation into a thread's ownership list.
void kmalloc_track(void* ptr, NevaThread* owner) {
    if (!ptr || !owner) return;

    uint64_t flags = spinlock_acquire_irqsave(&g_heap_lock);
    HeapRegion* reg = NULL;
    BlockHeader* previous = NULL;
    BlockHeader* hdr = find_block_locked(ptr, &reg, &previous);
    (void)previous;
    if (!hdr || hdr->state != BLOCK_STATE_ALLOCATED) {
        spinlock_release(&g_heap_lock);
        spinlock_irq_restore(flags);
        return;
    }

    BlockHeader* owner_hdr = hdr;
    if (ptr != (void*)owner) {
        HeapRegion* owner_reg = NULL;
        BlockHeader* owner_previous = NULL;
        owner_hdr = find_block_locked(owner, &owner_reg, &owner_previous);
        (void)owner_reg;
        (void)owner_previous;
    }
    if (!owner_header_valid(owner_hdr, owner)) {
        spinlock_release(&g_heap_lock);
        spinlock_irq_restore(flags);
        return;
    }
    if (hdr != owner_hdr && owner_hdr->owner != owner) {
        spinlock_release(&g_heap_lock);
        spinlock_irq_restore(flags);
        return;
    }
#ifdef NEVA_HEAP_PARANOID_AUDIT
    if (hdr != owner_hdr && !owner_link_valid_locked(owner_hdr)) {
        spinlock_release(&g_heap_lock);
        spinlock_irq_restore(flags);
        return;
    }
#endif

    // Tracking is idempotent for the same owner and cannot transfer an
    // allocation implicitly between owners.
    if (hdr->owner) {
        spinlock_release(&g_heap_lock);
        spinlock_irq_restore(flags);
        return;
    }

    BlockHeader* head = (BlockHeader*)owner->owned_allocs;
    if (head) {
        HeapRegion* head_reg = NULL;
        BlockHeader* head_prev = NULL;
        BlockHeader* valid_head = find_header_locked(head, &head_reg, &head_prev);
        (void)head_reg;
        (void)head_prev;
        if (!valid_head || valid_head->state != BLOCK_STATE_ALLOCATED
            || valid_head->owner != owner || valid_head->owner_prev_ref != 0) {
            spinlock_release(&g_heap_lock);
            spinlock_irq_restore(flags);
            return;
        }
    }

    hdr->owner = owner;
    hdr->owner_next = head;
    hdr->owner_prev_ref = 0;
    if (head) {
        head->owner_prev_ref = owner_ref_encode_locked(reg, hdr);
    }
    owner->owned_allocs = hdr;
    spinlock_release(&g_heap_lock);
    spinlock_irq_restore(flags);
}

// Free all allocations tracked under a thread.
void kfree_thread_owned(NevaThread* owner) {
    if (!owner) return;

    ReclaimedRegion reclaimed[4];
    uint32_t reclaimed_count = 0U;

    uint64_t flags = spinlock_acquire_irqsave(&g_heap_lock);
    if (!owner_allocation_valid_locked(owner)) {
        spinlock_release(&g_heap_lock);
        spinlock_irq_restore(flags);
        LOG_WARN0("kfree_thread_owned: rejected invalid owner\n");
        return;
    }

    size_t limit = owned_list_limit_locked();
    size_t visited = 0;
    int corrupted = 0;
    while (owner->owned_allocs) {
        if (visited++ >= limit) {
            corrupted = 1;
            break;
        }

        BlockHeader* listed = (BlockHeader*)owner->owned_allocs;
        HeapRegion* reg = NULL;
        BlockHeader* previous = NULL;
        BlockHeader* hdr = find_header_locked(listed, &reg, &previous);
        if (!hdr || hdr->state != BLOCK_STATE_ALLOCATED || hdr->owner != owner) {
            corrupted = 1;
            break;
        }

        BlockHeader* next_owned = hdr->owner_next;
        owner->owned_allocs = next_owned;
        if (next_owned) next_owned->owner_prev_ref = 0;
        hdr->owner = NULL;
        hdr->owner_next = NULL;
        hdr->owner_prev_ref = 0;

        ReclaimedRegion slot = { 0, -1 };
        free_block_locked(reg, hdr, previous,
                          reclaimed_count < 4U ? &slot : NULL);
        if (slot.paddr != 0 && slot.order >= 0 && reclaimed_count < 4U) {
            reclaimed[reclaimed_count++] = slot;
        }
    }

    spinlock_release(&g_heap_lock);
    spinlock_irq_restore(flags);
#ifndef NEVA_HOST_TEST
    for (uint32_t i = 0; i < reclaimed_count; i++) {
        pmm_free_pages(reclaimed[i].paddr, reclaimed[i].order);
    }
#else
    (void)reclaimed;
    (void)reclaimed_count;
#endif
    if (corrupted) LOG_WARN0("kfree_thread_owned: corrupt ownership list\n");
}
