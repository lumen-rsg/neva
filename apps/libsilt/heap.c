//
// libsilt — Heap allocator (malloc/free/realloc) on top of sys_sbrk
//

#include "libsilt.h"
#include "../libneva.h"

// Block header placed before each allocation
typedef struct BlockHeader {
    size_t size;     // Size of the data area (not including this header)
    int    is_free;
} BlockHeader;

#define HEADER_SIZE  sizeof(BlockHeader)
#define ALIGNMENT    16
#define ALIGN(x)     (((x) + ALIGNMENT - 1) & ~(ALIGNMENT - 1))
#define MIN_BLOCK    (HEADER_SIZE + ALIGNMENT)

// Heap state
static BlockHeader* heap_start = NULL;
static BlockHeader* heap_end   = NULL;

// Initialize the heap on first use
static void heap_init(void) {
    if (heap_start) return;
    void* brk = sys_sbrk(0);
    heap_start = (BlockHeader*)brk;
    heap_end   = heap_start;
}

// Get the next block in the heap, or NULL if at the end
static BlockHeader* next_block(BlockHeader* blk) {
    uintptr_t addr = (uintptr_t)blk + HEADER_SIZE + blk->size;
    if (addr >= (uintptr_t)heap_end) return NULL;
    return (BlockHeader*)addr;
}

// Coalesce free blocks starting at blk
static void coalesce(BlockHeader* blk) {
    while (blk) {
        BlockHeader* nxt = next_block(blk);
        if (nxt && nxt->is_free) {
            blk->size += HEADER_SIZE + nxt->size;
            // Continue checking if the merged block is followed by another free block
        } else {
            break;
        }
    }
}

void* malloc(size_t size) {
    if (size == 0) return NULL;
    size = ALIGN(size);
    heap_init();

    // First-fit search through existing blocks
    BlockHeader* blk = heap_start;
    while (blk && blk < heap_end) {
        if (blk->is_free && blk->size >= size) {
            // Split if remainder is large enough
            if (blk->size >= size + MIN_BLOCK) {
                BlockHeader* remainder = (BlockHeader*)((uintptr_t)blk + HEADER_SIZE + size);
                remainder->size = blk->size - size - HEADER_SIZE;
                remainder->is_free = 1;
                blk->size = size;
            }
            blk->is_free = 0;
            return (void*)((uintptr_t)blk + HEADER_SIZE);
        }
        blk = next_block(blk);
    }

    // No free block found — extend the heap
    size_t total = HEADER_SIZE + size;
    // Round up to page boundary for efficiency
    if (total < 4096) total = 4096;
    total = (total + 4095) & ~(size_t)4095;

    void* new_brk = sys_sbrk((intptr_t)total);
    if (new_brk == (void*)-1) return NULL;

    // Create block at the old heap_end
    BlockHeader* new_blk = heap_end;
    new_blk->size = total - HEADER_SIZE;
    new_blk->is_free = 0;

    // sys_sbrk(total) returned old_brk. New brk = old_brk + total.
    // heap_end was old_brk, now it's old_brk + total = new_blk + total.
    heap_end = (BlockHeader*)((uintptr_t)new_blk + total);

    // If this block is larger than requested, split
    if (new_blk->size >= size + MIN_BLOCK) {
        BlockHeader* remainder = (BlockHeader*)((uintptr_t)new_blk + HEADER_SIZE + size);
        remainder->size = new_blk->size - size - HEADER_SIZE;
        remainder->is_free = 1;
        new_blk->size = size;
    }

    return (void*)((uintptr_t)new_blk + HEADER_SIZE);
}

void free(void* ptr) {
    if (!ptr) return;
    BlockHeader* blk = (BlockHeader*)((uintptr_t)ptr - HEADER_SIZE);
    blk->is_free = 1;
    coalesce(blk);
}

void* realloc(void* ptr, size_t size) {
    if (!ptr) return malloc(size);
    if (size == 0) { free(ptr); return NULL; }
    size = ALIGN(size);

    BlockHeader* blk = (BlockHeader*)((uintptr_t)ptr - HEADER_SIZE);
    if (blk->size >= size) return ptr;  // Already large enough

    // Allocate new block, copy, free old
    void* new_ptr = malloc(size);
    if (!new_ptr) return NULL;
    size_t copy_size = blk->size < size ? blk->size : size;
    memcpy(new_ptr, ptr, copy_size);
    free(ptr);
    return new_ptr;
}

void* calloc(size_t nmemb, size_t size) {
    size_t total = nmemb * size;
    // Overflow check
    if (nmemb != 0 && total / nmemb != size) return NULL;
    void* ptr = malloc(total);
    if (ptr) memset(ptr, 0, total);
    return ptr;
}
