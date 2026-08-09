//
// Created by cv2 on 27.03.2026.
//
// Two-phase heap allocator:
//   Phase 1 (pre-MMU): 128 KB static BSS bootstrap heap
//   Phase 2 (post-PMM): dynamically allocated regions from PMM buddy allocator
//
// Blocks use 32-byte headers with a first-fit scan and bidirectional coalescing.
// When all regions are full, the heap auto-grows by requesting contiguous pages
// from the PMM buddy allocator (up to 4 MB per growth step).
//

#include <stdint.h>
#include <stddef.h>
#include "debug.h"
#include "memory.h"
#include "pmm.h"
#include "spinlock.h"
#include "thread.h"

// --- Bootstrap heap (phase 1, pre-PMM) ---
#define BOOTSTRAP_HEAP_SIZE (128 * 1024)  // 128 KB
#define ALIGNMENT       16
#define BLOCK_STATE_ALLOCATED 0xA110CA7EU
#define BLOCK_STATE_FREE      0xF4EEB10CU
#define BLOCK_GUARD           0x4E45564148454150ULL

// Block header: sits immediately before user data.
// Total block = header + user area, size is always aligned to 16 bytes.
typedef struct BlockHeader {
    uint32_t size;              // Total block size including header (always 16-aligned)
    uint32_t state;             // BLOCK_STATE_ALLOCATED or BLOCK_STATE_FREE
    struct BlockHeader* owner_next; // Next block in owner thread's allocation list
    NevaThread* owner;          // Owning thread, or NULL for untracked allocations
    uint64_t guard;             // Detects malformed or partial headers
} BlockHeader;

#define HEADER_SIZE     sizeof(BlockHeader)
#define MIN_BLOCK       (HEADER_SIZE + ALIGNMENT)

_Static_assert(sizeof(BlockHeader) == 32, "BlockHeader must remain 32 bytes");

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

static _Alignas(ALIGNMENT) uint8_t bootstrap_heap[BOOTSTRAP_HEAP_SIZE];
static HeapRegion heap_regions[MAX_HEAP_REGIONS];
static int heap_region_count = 0;
static SpinLock g_heap_lock;
static size_t rejected_frees = 0;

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

static int region_layout_valid(const HeapRegion* reg) {
    if (!region_descriptor_valid(reg)) return 0;

    size_t offset = 0;
    int previous_free = 0;
    while (offset < reg->used) {
        BlockHeader* hdr = (BlockHeader*)(reg->base + offset);
        if (!block_valid(reg, offset, hdr)) return 0;
        int current_free = hdr->state == BLOCK_STATE_FREE;
        if (previous_free && current_free) return 0;
        previous_free = current_free;
        offset += hdr->size;
    }
    return offset == reg->used;
}

// ============================================================================
// Early init — called before any kmalloc use
// ============================================================================

void kmalloc_early_init(void) {
    spinlock_init(&g_heap_lock);
    heap_regions[0].base = bootstrap_heap;
    heap_regions[0].size = BOOTSTRAP_HEAP_SIZE;
    heap_regions[0].used = 0;
    heap_regions[0].pmm_order = -1;  // BSS, not from PMM
    heap_region_count = 1;
    rejected_frees = 0;
}

// ============================================================================
// Dynamic init — call after pmm_init + mmu_init
// ============================================================================

void kmalloc_init_dynamic(void) {
    if (heap_region_count >= MAX_HEAP_REGIONS) {
        LOG_WARN0("kmalloc: no slot for dynamic heap\n");
        return;
    }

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

    // Calculate the smallest PMM order that can contain this allocation.
    if (min_size > SIZE_MAX - (PAGE_SIZE - 1)) return 0;
    size_t needed_pages = (min_size + PAGE_SIZE - 1) / PAGE_SIZE;
    if (needed_pages == 0 || needed_pages > ((size_t)1 << BUDDY_MAX_ORDER)) return 0;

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

    size_t total = 0;
    if (allocation_size(size, &total) < 0) {
        LOG_WARN0("kmalloc: rejected overflowing allocation size\n");
        return NULL;
    }

    uint64_t flags = spinlock_acquire_irqsave(&g_heap_lock);

    // Pass 1: First-fit search across all regions
    for (int r = 0; r < heap_region_count; r++) {
        HeapRegion* reg = &heap_regions[r];
        if (!region_layout_valid(reg)) goto corrupt;

        size_t offset = 0;
        while (offset < reg->used) {
            BlockHeader* hdr = (BlockHeader*)(reg->base + offset);
            if (hdr->state == BLOCK_STATE_FREE && hdr->size >= total) {
                // Split if remainder is large enough
                if (hdr->size - total >= MIN_BLOCK) {
                    BlockHeader* rem = (BlockHeader*)(reg->base + offset + total);
                    rem->size = hdr->size - total;
                    rem->state = BLOCK_STATE_FREE;
                    rem->owner_next = NULL;
                    rem->owner = NULL;
                    rem->guard = BLOCK_GUARD;
                    hdr->size = total;
                }
                hdr->state = BLOCK_STATE_ALLOCATED;
                hdr->owner_next = NULL;
                hdr->owner = NULL;
                hdr->guard = BLOCK_GUARD;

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
        if (total <= reg->size - reg->used) {
            BlockHeader* hdr = (BlockHeader*)(reg->base + reg->used);
            hdr->size = (uint32_t)total;
            hdr->state = BLOCK_STATE_ALLOCATED;
            hdr->owner_next = NULL;
            hdr->owner = NULL;
            hdr->guard = BLOCK_GUARD;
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
        hdr->state = BLOCK_STATE_ALLOCATED;
        hdr->owner_next = NULL;
        hdr->owner = NULL;
        hdr->guard = BLOCK_GUARD;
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

corrupt:
    spinlock_release(&g_heap_lock);
    spinlock_irq_restore(flags);
    LOG_ERROR0("kmalloc: heap metadata corruption detected\n");
    return NULL;
}

// ============================================================================
// kfree — free a previously allocated block and coalesce neighbors
// ============================================================================

static BlockHeader* find_block_locked(void* ptr, HeapRegion** region_out,
                                      BlockHeader** previous_out) {
    uintptr_t address = (uintptr_t)ptr;
    if ((address & (ALIGNMENT - 1)) != 0) return NULL;

    for (int r = 0; r < heap_region_count; r++) {
        HeapRegion* reg = &heap_regions[r];
        if (!region_descriptor_valid(reg)) return NULL;

        uintptr_t base = (uintptr_t)reg->base;
        if (address < base + HEADER_SIZE || address >= base + reg->used) continue;
        if (!region_layout_valid(reg)) return NULL;

        size_t offset = 0;
        BlockHeader* previous = NULL;
        while (offset < reg->used) {
            BlockHeader* hdr = (BlockHeader*)(reg->base + offset);
            if (!block_valid(reg, offset, hdr)) return NULL;
            if ((uint8_t*)hdr + HEADER_SIZE == (uint8_t*)ptr) {
                *region_out = reg;
                *previous_out = previous;
                return hdr;
            }
            previous = hdr;
            offset += hdr->size;
        }
        return NULL;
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
        if (!region_descriptor_valid(reg)) return NULL;

        uintptr_t base = (uintptr_t)reg->base;
        if (address < base || address >= base + reg->used) continue;
        if (!region_layout_valid(reg)) return NULL;

        size_t offset = 0;
        BlockHeader* previous = NULL;
        while (offset < reg->used) {
            BlockHeader* hdr = (BlockHeader*)(reg->base + offset);
            if ((uintptr_t)hdr == address) {
                *region_out = reg;
                *previous_out = previous;
                return hdr;
            }
            previous = hdr;
            offset += hdr->size;
        }
        return NULL;
    }
    return NULL;
}

static int owner_allocation_valid_locked(NevaThread* owner) {
    HeapRegion* reg = NULL;
    BlockHeader* previous = NULL;
    BlockHeader* hdr = find_block_locked(owner, &reg, &previous);
    (void)reg;
    (void)previous;
    return hdr && hdr->state == BLOCK_STATE_ALLOCATED
        && hdr->size >= HEADER_SIZE + offsetof(NevaThread, owned_allocs)
            + sizeof(owner->owned_allocs);
}

static size_t owned_list_limit_locked(void) {
    size_t limit = 0;
    for (int r = 0; r < heap_region_count; r++) {
        limit += heap_regions[r].used / MIN_BLOCK + 1;
    }
    return limit;
}

static int owner_unlink_locked(BlockHeader* hdr) {
    NevaThread* owner = hdr->owner;
    if (!owner) return hdr->owner_next == NULL ? 0 : -1;
    if (!owner_allocation_valid_locked(owner)) return -1;

    // The owner object contains the list head. Freeing it individually while
    // other entries remain would strand their owner back-references.
    if ((uint8_t*)hdr + HEADER_SIZE == (uint8_t*)owner
        && (owner->owned_allocs != hdr || hdr->owner_next != NULL)) {
        return -1;
    }

    BlockHeader* current = (BlockHeader*)owner->owned_allocs;
    BlockHeader* list_previous = NULL;
    size_t limit = owned_list_limit_locked();
    size_t visited = 0;
    while (current && visited++ < limit) {
        HeapRegion* reg = NULL;
        BlockHeader* previous = NULL;
        current = find_header_locked(current, &reg, &previous);
        (void)reg;
        (void)previous;
        if (!current || current->state != BLOCK_STATE_ALLOCATED
            || current->owner != owner) {
            return -1;
        }
        if (current == hdr) {
            if (list_previous) {
                list_previous->owner_next = hdr->owner_next;
            } else {
                owner->owned_allocs = hdr->owner_next;
            }
            hdr->owner = NULL;
            hdr->owner_next = NULL;
            return 0;
        }
        list_previous = current;
        current = current->owner_next;
    }
    return -1;
}

static int owner_link_valid_locked(BlockHeader* target) {
    NevaThread* owner = target->owner;
    if (!owner) return target->owner_next == NULL;
    if (!owner_allocation_valid_locked(owner)) return 0;

    BlockHeader* current = (BlockHeader*)owner->owned_allocs;
    size_t limit = owned_list_limit_locked();
    size_t visited = 0;
    int matches = 0;
    while (current && visited++ < limit) {
        HeapRegion* reg = NULL;
        BlockHeader* previous = NULL;
        current = find_header_locked(current, &reg, &previous);
        (void)reg;
        (void)previous;
        if (!current || current->state != BLOCK_STATE_ALLOCATED
            || current->owner != owner) {
            return 0;
        }
        if (current == target) matches++;
        current = current->owner_next;
    }
    return current == NULL && matches == 1;
}

static void free_block_locked(HeapRegion* reg, BlockHeader* hdr,
                              BlockHeader* previous) {
    size_t offset = (size_t)((uint8_t*)hdr - reg->base);
    hdr->state = BLOCK_STATE_FREE;
    hdr->owner = NULL;
    hdr->owner_next = NULL;
    hdr->guard = BLOCK_GUARD;

    size_t next_offset = offset + hdr->size;
    if (next_offset < reg->used) {
        BlockHeader* next = (BlockHeader*)(reg->base + next_offset);
        if (next->state == BLOCK_STATE_FREE) hdr->size += next->size;
    }

    if (previous && previous->state == BLOCK_STATE_FREE) {
        previous->size += hdr->size;
    }
}

void kfree(void* ptr) {
    if (!ptr) return;

    uint64_t flags = spinlock_acquire_irqsave(&g_heap_lock);
    HeapRegion* reg = NULL;
    BlockHeader* previous = NULL;
    BlockHeader* hdr = find_block_locked(ptr, &reg, &previous);
    if (!hdr || hdr->state != BLOCK_STATE_ALLOCATED
        || owner_unlink_locked(hdr) < 0) {
        rejected_frees++;
        spinlock_release(&g_heap_lock);
        spinlock_irq_restore(flags);
        LOG_WARN0("kfree: rejected invalid pointer or block state\n");
        return;
    }

    free_block_locked(reg, hdr, previous);

    spinlock_release(&g_heap_lock);
    spinlock_irq_restore(flags);
}

// ============================================================================
// Diagnostics
// ============================================================================

void kfree_all(void) {
    uint64_t flags = spinlock_acquire_irqsave(&g_heap_lock);
    for (int r = 0; r < heap_region_count; r++) {
        heap_regions[r].used = 0;
    }
    spinlock_release(&g_heap_lock);
    spinlock_irq_restore(flags);
}

size_t kmalloc_get_used(void) {
    uint64_t flags = spinlock_acquire_irqsave(&g_heap_lock);
    size_t total = 0;
    for (int r = 0; r < heap_region_count; r++) {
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
    return total;
}

size_t kmalloc_get_size(void) {
    uint64_t flags = spinlock_acquire_irqsave(&g_heap_lock);
    size_t total = 0;
    for (int r = 0; r < heap_region_count; r++) {
        total += heap_regions[r].size;
    }
    spinlock_release(&g_heap_lock);
    spinlock_irq_restore(flags);
    return total;
}

int kmalloc_check_invariants(void) {
    uint64_t flags = spinlock_acquire_irqsave(&g_heap_lock);
    int valid = heap_region_count > 0 && heap_region_count <= MAX_HEAP_REGIONS;

    for (int r = 0; valid && r < heap_region_count; r++) {
        valid = region_layout_valid(&heap_regions[r]);
        uintptr_t start = (uintptr_t)heap_regions[r].base;
        uintptr_t end = start + heap_regions[r].size;
        for (int other = 0; valid && other < r; other++) {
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
    uint64_t flags = spinlock_acquire_irqsave(&g_heap_lock);
    size_t result = rejected_frees;
    spinlock_release(&g_heap_lock);
    spinlock_irq_restore(flags);
    return result;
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
    (void)reg;
    (void)previous;
    if (!hdr || hdr->state != BLOCK_STATE_ALLOCATED
        || !owner_allocation_valid_locked(owner)) {
        spinlock_release(&g_heap_lock);
        spinlock_irq_restore(flags);
        return;
    }

    HeapRegion* owner_reg = NULL;
    BlockHeader* owner_previous = NULL;
    BlockHeader* owner_hdr = find_block_locked(owner, &owner_reg, &owner_previous);
    (void)owner_reg;
    (void)owner_previous;
    if (hdr != owner_hdr
        && (!owner_hdr || owner_hdr->owner != owner
            || !owner_link_valid_locked(owner_hdr))) {
        spinlock_release(&g_heap_lock);
        spinlock_irq_restore(flags);
        return;
    }

    // Tracking is idempotent for the same owner and cannot transfer an
    // allocation implicitly between owners.
    if (hdr->owner) {
        spinlock_release(&g_heap_lock);
        spinlock_irq_restore(flags);
        return;
    }

    BlockHeader* head = (BlockHeader*)owner->owned_allocs;
    if (head && !owner_link_valid_locked(head)) {
        spinlock_release(&g_heap_lock);
        spinlock_irq_restore(flags);
        return;
    }

    hdr->owner = owner;
    hdr->owner_next = (BlockHeader*)owner->owned_allocs;
    owner->owned_allocs = hdr;
    spinlock_release(&g_heap_lock);
    spinlock_irq_restore(flags);
}

// Free all allocations tracked under a thread.
void kfree_thread_owned(NevaThread* owner) {
    if (!owner) return;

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

        owner->owned_allocs = hdr->owner_next;
        hdr->owner = NULL;
        hdr->owner_next = NULL;
        free_block_locked(reg, hdr, previous);
    }

    spinlock_release(&g_heap_lock);
    spinlock_irq_restore(flags);
    if (corrupted) LOG_WARN0("kfree_thread_owned: corrupt ownership list\n");
}
