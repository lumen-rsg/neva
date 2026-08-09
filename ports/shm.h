//
// Shared Memory Interface for Neva Microkernel
//
// Provides inter-process shared memory regions via the handle table.
// ShmRegion is a NevaObject — can be transferred between processes via IPC.
//

#pragma once
#include "object.h"
#include <stdint.h>
#include <stddef.h>

// Shared memory region — a kernel object backed by physical pages
typedef struct ShmRegion {
    NevaObject  base;
    uintptr_t*  pages;         // Array of physical page addresses
    uint32_t    page_count;    // Number of pages
    uint8_t     owns_pages;    // 1 = free pages on destroy, 0 = borrowed (framebuffer)
} ShmRegion;

// Per-process SHM mapping tracking
#define SHM_MAX_MAPPINGS 8

typedef struct ShmMapping {
    uint32_t    handle;        // Handle number (0 = slot free)
    uintptr_t   vaddr;         // Virtual address where mapped
    uint32_t    page_count;    // Number of pages mapped
    ShmRegion*  region;        // Mapping-held object reference
    uint8_t     writable;      // Effective mapping protection
} ShmMapping;

// Create a new shared memory region of the given size.
// Returns a ShmRegion*, or NULL on failure.
ShmRegion* shm_create(size_t size);

// Create a ShmRegion wrapping existing physical pages (for framebuffer).
// Does NOT take ownership of the pages (owns_pages = 0).
ShmRegion* shm_create_from_pages(uintptr_t* pages, uint32_t page_count);

// Map a ShmRegion into a thread's address space.
// Returns the virtual address where mapped, or 0 on failure.
struct NevaThread;
uintptr_t shm_map(struct NevaThread* t, ShmRegion* shm, uint32_t handle,
                  uint32_t rights);

// Unmap a ShmRegion from a thread's address space.
// Returns 0 on success, -1 on failure.
int shm_unmap(struct NevaThread* t, uint32_t handle);

// Remove every mapping without consulting the process handle table. Used by
// exec/exit after handles may have been revoked or closed.
void shm_unmap_all(struct NevaThread* t);
