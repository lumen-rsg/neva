//
// Created by cv2 on 27.03.2026.
//
// Two-phase heap allocator:
//   Phase 1 (pre-MMU): 128 KB static BSS bootstrap heap
//   Phase 2 (post-PMM): dynamically allocated regions from PMM buddy allocator
//
// Blocks use 16-byte headers with a free-list (first-fit) and forward coalescing.
// When all regions are full, the heap auto-grows by requesting contiguous pages
// from the PMM buddy allocator (up to 4 MB per growth step).
//

#include <stdint.h>
#include <stddef.h>
#include "debug.h"
#include "pmm.h"
#include "spinlock.h"

// --- Bootstrap heap (phase 1, pre-PMM) ---
#define BOOTSTRAP_HEAP_SIZE (128 * 1024)  // 128 KB
#define ALIGNMENT       16
#define HEADER_SIZE     ALIGNMENT         // BlockHeader is exactly 16 bytes
#define MIN_BLOCK       (HEADER_SIZE + ALIGNMENT)

// Block header: sits immediately before user data.
// Total block = header + user area, size is always aligned to 16 bytes.
typedef struct BlockHeader {
    uint32_t size;              // Total block size including header (always 16-aligned)
    uint8_t  is_free;           // Non-zero = this block is free
    uint8_t  _pad[3];           // Padding for alignment
    struct BlockHeader* owner_next; // Next block in owner thread's allocation list
} BlockHeader;

// --- Multi-region heap ---
#define MAX_HEAP_REGIONS  8
#define HEAP_GROW_ORDER   7   // 2^7 = 128 pages = 512 KB default growth step
#define HEAP_INIT_ORDER   8   // 2^8 = 256 pages = 1 MB initial dynamic heap

typedef struct {
    uint8_t* base;
    size_t   size;       // Total bytes in this region
    size_t   used;       // High-water mark (bytes consumed from start)
    int      pmm_order;  // PMM buddy order used for this region (-1 = BSS)
} HeapRegion;

static uint8_t bootstrap_heap[BOOTSTRAP_HEAP_SIZE];
static HeapRegion heap_regions[MAX_HEAP_REGIONS];
static int heap_region_count = 0;
static SpinLock g_heap_lock;

// Align up to ALIGNMENT boundary
static size_t align_up(size_t val) {
    return (val + ALIGNMENT - 1) & ~(ALIGNMENT - 1);
}

// ============================================================================
// Early init — called before any kmalloc use
// ============================================================================

void kmalloc_early_init(void) {
    heap_regions[0].base = bootstrap_heap;
    heap_regions[0].size = BOOTSTRAP_HEAP_SIZE;
    heap_regions[0].used = 0;
    heap_regions[0].pmm_order = -1;  // BSS, not from PMM
    heap_region_count = 1;
}

// ============================================================================
// Dynamic init — call after pmm_init + mmu_init
// ============================================================================

void kmalloc_init_dynamic(void) {
    // Allocate initial dynamic heap from PMM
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
    if (slot >= MAX_HEAP_REGIONS) return;

    heap_regions[slot].base = (uint8_t*)pages;
    heap_regions[slot].size = (size_t)(1 << order) * PAGE_SIZE;
    heap_regions[slot].used = 0;
    heap_regions[slot].pmm_order = order;
    heap_region_count++;

    LOG_INFO_U("kmalloc: dynamic heap ", (uint32_t)heap_regions[slot].size);
    LOG_INFO0(" bytes at ");
    LOG_INFO_X("", (uint32_t)(uintptr_t)heap_regions[slot].base);
    LOG_INFO0("\n");

    // Self-test: verify the PMM pages are writable
    {
        volatile uint8_t* test = (volatile uint8_t*)heap_regions[slot].base;
        test[0] = 0xAA;
        test[4095] = 0x55;
        if (test[0] != 0xAA || test[4095] != 0x55) {
            LOG_ERROR0("kmalloc: dynamic heap self-test FAILED!\n");
        }
    }
}

// Grow the heap by allocating a new region from PMM.
// Called while holding g_heap_lock.
// min_size: minimum bytes needed (including header).
// Returns 1 on success, 0 on failure.
static int heap_grow(size_t min_size) {
    if (heap_region_count >= MAX_HEAP_REGIONS) return 0;

    // Calculate the PMM order needed
    size_t needed_pages = (min_size + PAGE_SIZE - 1) / PAGE_SIZE;
    int order = HEAP_GROW_ORDER;  // Default: 512 KB

    // If the request is larger than default, use a bigger order
    size_t default_pages = (size_t)1 << HEAP_GROW_ORDER;
    if (needed_pages > default_pages) {
        order = 0;
        while ((size_t)(1 << order) < needed_pages && order < BUDDY_MAX_ORDER) {
            order++;
        }
    }

    uintptr_t pages = 0;
    for (int try = order; try >= 0; try--) {
        pages = pmm_alloc_pages(try);
        if (pages) {
            order = try;
            break;
        }
    }
    if (!pages) return 0;

    int slot = heap_region_count;
    heap_regions[slot].base = (uint8_t*)pages;
    heap_regions[slot].size = (size_t)(1 << order) * PAGE_SIZE;
    heap_regions[slot].used = 0;
    heap_regions[slot].pmm_order = order;
    heap_region_count++;

    return 1;
}

// ============================================================================
// kmalloc — allocate zeroed, 16-byte aligned memory
// ============================================================================

void* kmalloc(size_t size) {
    if (size == 0) return NULL;

    size_t total = align_up(size + HEADER_SIZE);
    if (total < MIN_BLOCK) total = MIN_BLOCK;

    uint64_t flags = spinlock_acquire_irqsave(&g_heap_lock);

    // Pass 1: First-fit search across all regions
    for (int r = 0; r < heap_region_count; r++) {
        HeapRegion* reg = &heap_regions[r];
        size_t offset = 0;
        while (offset < reg->used) {
            BlockHeader* hdr = (BlockHeader*)(reg->base + offset);
            if (hdr->is_free && hdr->size >= total) {
                // Split if remainder is large enough
                if (hdr->size >= total + MIN_BLOCK) {
                    BlockHeader* rem = (BlockHeader*)(reg->base + offset + total);
                    rem->size = hdr->size - total;
                    rem->is_free = 1;
                    hdr->size = total;
                }
                hdr->is_free = 0;

                void* ptr = (uint8_t*)hdr + HEADER_SIZE;
                for (size_t i = 0; i < size; i++) ((uint8_t*)ptr)[i] = 0;
                spinlock_release(&g_heap_lock);
                spinlock_irq_restore(flags);
                return ptr;
            }
            offset += hdr->size;
        }
    }

    // Pass 2: Bump allocator — find a region with space at the end
    for (int r = 0; r < heap_region_count; r++) {
        HeapRegion* reg = &heap_regions[r];
        if (reg->used + total <= reg->size) {
            BlockHeader* hdr = (BlockHeader*)(reg->base + reg->used);
            hdr->size = (uint32_t)total;
            hdr->is_free = 0;
            reg->used += total;

            void* ptr = (uint8_t*)hdr + HEADER_SIZE;
            for (size_t i = 0; i < size; i++) ((uint8_t*)ptr)[i] = 0;
            spinlock_release(&g_heap_lock);
            spinlock_irq_restore(flags);
            return ptr;
        }
    }

    // Pass 3: All regions full — grow from PMM
    if (heap_grow(total)) {
        HeapRegion* reg = &heap_regions[heap_region_count - 1];
        BlockHeader* hdr = (BlockHeader*)(reg->base + reg->used);
        hdr->size = (uint32_t)total;
        hdr->is_free = 0;
        reg->used += total;

        void* ptr = (uint8_t*)hdr + HEADER_SIZE;
        for (size_t i = 0; i < size; i++) ((uint8_t*)ptr)[i] = 0;
        spinlock_release(&g_heap_lock);
        spinlock_irq_restore(flags);
        return ptr;
    }

    spinlock_release(&g_heap_lock);
    spinlock_irq_restore(flags);
    LOG_WARN0("kmalloc(");
    LOG_WARN_U("", size);
    LOG_WARN0(") failed — heap exhausted.\n");
    return NULL;
}

// ============================================================================
// kfree — free a previously allocated block and coalesce neighbors
// ============================================================================

void kfree(void* ptr) {
    if (!ptr) return;

    uint64_t flags = spinlock_acquire_irqsave(&g_heap_lock);

    BlockHeader* hdr = (BlockHeader*)((uint8_t*)ptr - HEADER_SIZE);

    // Find which region this block belongs to
    HeapRegion* reg = NULL;
    for (int r = 0; r < heap_region_count; r++) {
        if ((uint8_t*)hdr >= heap_regions[r].base &&
            (uint8_t*)hdr < heap_regions[r].base + heap_regions[r].size) {
            reg = &heap_regions[r];
            break;
        }
    }

    if (!reg) {
        // Pointer doesn't belong to any heap region
        spinlock_release(&g_heap_lock);
        spinlock_irq_restore(flags);
        return;
    }

    hdr->is_free = 1;

    // Forward coalesce: merge with subsequent free blocks within this region
    size_t offset = (size_t)((uint8_t*)hdr - reg->base);
    while (offset < reg->used) {
        BlockHeader* current = (BlockHeader*)(reg->base + offset);
        size_t next_offset = offset + current->size;

        if (next_offset >= reg->used) break;

        BlockHeader* next = (BlockHeader*)(reg->base + next_offset);
        if (next->is_free) {
            current->size += next->size;
        } else {
            break;
        }
    }

    spinlock_release(&g_heap_lock);
    spinlock_irq_restore(flags);
}

// ============================================================================
// Diagnostics
// ============================================================================

void kfree_all(void) {
    for (int r = 0; r < heap_region_count; r++) {
        heap_regions[r].used = 0;
    }
}

size_t kmalloc_get_used(void) {
    size_t total = 0;
    for (int r = 0; r < heap_region_count; r++) {
        total += heap_regions[r].used;
    }
    return total;
}

size_t kmalloc_get_size(void) {
    size_t total = 0;
    for (int r = 0; r < heap_region_count; r++) {
        total += heap_regions[r].size;
    }
    return total;
}

// ============================================================================
// Per-Thread Memory Ownership Tracking
// ============================================================================

#include "thread.h"

// Link an existing allocation into a thread's ownership list.
void kmalloc_track(void* ptr, NevaThread* owner) {
    if (!ptr || !owner) return;

    BlockHeader* hdr = (BlockHeader*)((uint8_t*)ptr - HEADER_SIZE);
    uint64_t flags = spinlock_acquire_irqsave(&g_heap_lock);
    hdr->owner_next = (BlockHeader*)owner->owned_allocs;
    owner->owned_allocs = hdr;
    spinlock_release(&g_heap_lock);
    spinlock_irq_restore(flags);
}

// Free all allocations tracked under a thread.
void kfree_thread_owned(NevaThread* owner) {
    if (!owner || !owner->owned_allocs) return;

    // Pass 1: collect all live allocation pointers
    #define MAX_OWNED_FREE 128
    void* ptrs[MAX_OWNED_FREE];
    int count = 0;

    uint64_t flags = spinlock_acquire_irqsave(&g_heap_lock);
    BlockHeader* hdr = (BlockHeader*)owner->owned_allocs;
    owner->owned_allocs = NULL;

    while (hdr && count < MAX_OWNED_FREE) {
        if (!hdr->is_free) {
            ptrs[count++] = (uint8_t*)hdr + HEADER_SIZE;
        }
        hdr = hdr->owner_next;
    }
    spinlock_release(&g_heap_lock);
    spinlock_irq_restore(flags);

    // Pass 2: free them all
    for (int i = 0; i < count; i++) {
        kfree(ptrs[i]);
    }
}
