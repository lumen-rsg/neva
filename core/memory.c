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

#include "physical_access.h"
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
#define BLOCK_STATE_ALLOCATED 0xA110U
#define BLOCK_STATE_FREE      0xF4EEU
#define BLOCK_GUARD           0x4E56U
#define OWNER_REF_OFFSET_MASK ((1U << 25) - 1U)

// Block header: sits immediately before user data.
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

// --- Multi-region heap ---
#define MAX_HEAP_REGIONS  64
#define HEAP_GROW_ORDER   7   // 2^7 = 128 pages = 512 KB default growth step
#define HEAP_INIT_ORDER   10  // 2^10 = 1024 pages = 4 MB initial dynamic heap

typedef struct {
    uint8_t*     base;
    size_t       size;            // Total bytes in this region
    size_t       used;            // High-water mark (bytes consumed from start)
    int          pmm_order;       // PMM buddy order used for this region (-1 = BSS)
    uint32_t     last_block_size; // Size of tail block ending at used
    BlockHeader* free_head;       // Doubly-linked free list within this region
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

static inline FreeLinks* free_links(BlockHeader* hdr) {
    return (FreeLinks*)((uint8_t*)hdr + HEADER_SIZE);
}

static void free_list_insert_locked(HeapRegion* reg, BlockHeader* hdr) {
    FreeLinks* links = free_links(hdr);
    links->prev = NULL;
    links->next = reg->free_head;
    if (reg->free_head) {
        free_links(reg->free_head)->prev = hdr;
    }
    reg->free_head = hdr;
}

static void free_list_remove_locked(HeapRegion* reg, BlockHeader* hdr) {
    FreeLinks* links = free_links(hdr);
    if (links->prev) {
        free_links(links->prev)->next = links->next;
    } else {
        reg->free_head = links->next;
    }
    if (links->next) {
        free_links(links->next)->prev = links->prev;
    }
    links->prev = NULL;
    links->next = NULL;
}

static void zero_payload_words(void* ptr, size_t payload_bytes) {
    uint64_t* words = (uint64_t*)ptr;
    size_t word_count = payload_bytes / sizeof(uint64_t);
    for (size_t i = 0; i < word_count; i++) {
        words[i] = 0;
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
    BlockHeader* node = reg->free_head;
    BlockHeader* prev_node = NULL;
    size_t max_nodes = reg->used / MIN_BLOCK + 1U;
    while (node && listed_free < max_nodes) {
        uintptr_t addr = (uintptr_t)node;
        uintptr_t base = (uintptr_t)reg->base;
        if (addr < base || addr >= base + reg->used
            || ((addr - base) & (ALIGNMENT - 1)) != 0) {
            return 0;
        }
        size_t node_offset = (size_t)(addr - base);
        if (!block_valid(reg, node_offset, node)
            || node->state != BLOCK_STATE_FREE) {
            return 0;
        }
        const FreeLinks* links = (const FreeLinks*)((const uint8_t*)node + HEADER_SIZE);
        if (links->prev != prev_node) return 0;
        listed_free++;
        prev_node = node;
        node = links->next;
    }
    return node == NULL && listed_free == free_count;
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
    heap_regions[0].last_block_size = 0;
    heap_regions[0].free_head = NULL;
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

    heap_regions[slot].base = physical_to_kernel(pages);
    heap_regions[slot].size = (size_t)(1 << order) * PAGE_SIZE;
    heap_regions[slot].used = 0;
    heap_regions[slot].pmm_order = order;
    heap_regions[slot].last_block_size = 0;
    heap_regions[slot].free_head = NULL;
    heap_region_count++;

    LOG_INFO_U("kmalloc: dynamic heap bytes=", heap_regions[slot].size);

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
    heap_regions[slot].base = physical_to_kernel(pages);
    heap_regions[slot].size = (size_t)(1 << order) * PAGE_SIZE;
    heap_regions[slot].used = 0;
    heap_regions[slot].pmm_order = order;
    heap_regions[slot].last_block_size = 0;
    heap_regions[slot].free_head = NULL;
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

    // Pass 1: First-fit search across each region's explicit free list
    for (int r = 0; r < heap_region_count; r++) {
        HeapRegion* reg = &heap_regions[r];
        if (!region_descriptor_valid(reg)) goto corrupt;

        uintptr_t base = (uintptr_t)reg->base;
        BlockHeader* hdr = reg->free_head;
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
            BlockHeader* next_free = free_links(hdr)->next;
            if (hdr->size >= total) {
                free_list_remove_locked(reg, hdr);
                // Split if remainder is large enough
                if (hdr->size - total >= MIN_BLOCK) {
                    BlockHeader* rem = (BlockHeader*)(reg->base + offset + total);
                    rem->size = (uint32_t)(hdr->size - total);
                    rem->state = BLOCK_STATE_FREE;
                    rem->guard = BLOCK_GUARD;
                    rem->owner_next = NULL;
                    rem->owner = NULL;
                    rem->prev_size = (uint32_t)total;
                    rem->owner_prev_ref = 0;
                    hdr->size = (uint32_t)total;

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
                hdr->state = BLOCK_STATE_ALLOCATED;
                hdr->guard = BLOCK_GUARD;
                hdr->owner_next = NULL;
                hdr->owner = NULL;
                hdr->owner_prev_ref = 0;

                void* ptr = (uint8_t*)hdr + HEADER_SIZE;
                size_t payload_size = hdr->size - HEADER_SIZE;
                spinlock_release(&g_heap_lock);
                spinlock_irq_restore(flags);
                zero_payload_words(ptr, payload_size);
                return ptr;
            }
            hdr = next_free;
        }
    }

    // Pass 2: Bump allocator — find a region with space at the end
    for (int r = 0; r < heap_region_count; r++) {
        HeapRegion* reg = &heap_regions[r];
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

    // Pass 3: All regions full — grow from PMM
    if (heap_grow(total)) {
        HeapRegion* reg = &heap_regions[heap_region_count - 1];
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

    spinlock_release(&g_heap_lock);
    spinlock_irq_restore(flags);
    LOG_WARN_U("kmalloc failed, heap exhausted, bytes=", size);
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
    if (!region_descriptor_valid(reg)) return NULL;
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

static void free_block_locked(HeapRegion* reg, BlockHeader* hdr,
                              BlockHeader* previous) {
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
    } else {
        reg->last_block_size = coalesced->size;
    }
    free_list_insert_locked(reg, coalesced);
}

void kfree(void* ptr) {
    if (!ptr) return;

    uint64_t flags = spinlock_acquire_irqsave(&g_heap_lock);
    HeapRegion* reg = NULL;
    BlockHeader* previous = NULL;
    BlockHeader* hdr = find_block_locked(ptr, &reg, &previous);
    if (!hdr || hdr->state != BLOCK_STATE_ALLOCATED
        || owner_unlink_locked(reg, hdr) < 0) {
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
        heap_regions[r].last_block_size = 0;
        heap_regions[r].free_head = NULL;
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
        free_block_locked(reg, hdr, previous);
    }

    spinlock_release(&g_heap_lock);
    spinlock_irq_restore(flags);
    if (corrupted) LOG_WARN0("kfree_thread_owned: corrupt ownership list\n");
}
