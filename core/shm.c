//
// Shared Memory Implementation for Neva Microkernel
//
// Manages shared memory regions as NevaObject instances that can be
// transferred between processes via IPC handle transfer.
//

#include "shm.h"
#include "mmu.h"
#include "pmm.h"
#include "handle.h"
#include "thread.h"
#include "debug.h"
#include <stdint.h>
#include <stddef.h>

extern void* kmalloc(size_t size);
extern void  kfree(void* ptr);

// USER_SHM_BASE must match ports/mmu.h definition
#ifndef USER_SHM_BASE
#define USER_SHM_BASE 0x0000000004000000ULL
#endif

// Maximum SHM region size: 1 MB (256 pages)
#define SHM_MAX_PAGES 512

// ============================================================================
// ShmRegion NevaObject vtable
// ============================================================================

static void shm_destroy(NevaObject* self) {
    ShmRegion* shm = (ShmRegion*)self;
    if (shm->owns_pages && shm->pages) {
        for (uint32_t i = 0; i < shm->page_count; i++) {
            if (shm->pages[i]) {
                pmm_free_page(shm->pages[i]);
            }
        }
    }
    if (shm->pages) {
        kfree(shm->pages);
    }
    kfree(shm);
}

static const char* shm_get_type(NevaObject* self) {
    (void)self;
    return "shm";
}

static uint64_t shm_rpc(NevaObject* self, const NevaMessage* msg) {
    (void)self;
    (void)msg;
    return (uint64_t)-1; // ShmRegion has no RPC methods
}

static const INevaObjectVTable shm_vtable = {
    .destroy  = shm_destroy,
    .get_type = shm_get_type,
    .rpc      = shm_rpc,
};

// ============================================================================
// Public API
// ============================================================================

ShmRegion* shm_create(size_t size) {
    uint32_t page_count = (size + PAGE_SIZE - 1) / PAGE_SIZE;
    if (page_count == 0 || page_count > SHM_MAX_PAGES) return NULL;

    ShmRegion* shm = (ShmRegion*)kmalloc(sizeof(ShmRegion));
    if (!shm) return NULL;

    shm->pages = (uintptr_t*)kmalloc(page_count * sizeof(uintptr_t));
    if (!shm->pages) {
        kfree(shm);
        return NULL;
    }

    for (uint32_t i = 0; i < page_count; i++) {
        uintptr_t paddr = pmm_alloc_page();
        if (!paddr) {
            // Rollback: free already-allocated pages
            for (uint32_t j = 0; j < i; j++) {
                pmm_free_page(shm->pages[j]);
            }
            kfree(shm->pages);
            kfree(shm);
            return NULL;
        }
        shm->pages[i] = paddr;
    }

    object_init_typed(&shm->base, &shm_vtable, NEVA_OBJECT_SHM);
    shm->page_count = page_count;
    shm->refcount   = 0;
    shm->owns_pages = 1;
    shm->owner_pid  = 0;

    return shm;
}

ShmRegion* shm_create_from_pages(uintptr_t* pages, uint32_t page_count) {
    ShmRegion* shm = (ShmRegion*)kmalloc(sizeof(ShmRegion));
    if (!shm) return NULL;

    shm->pages = (uintptr_t*)kmalloc(page_count * sizeof(uintptr_t));
    if (!shm->pages) {
        kfree(shm);
        return NULL;
    }

    for (uint32_t i = 0; i < page_count; i++) {
        shm->pages[i] = pages[i];
    }

    object_init_typed(&shm->base, &shm_vtable, NEVA_OBJECT_SHM);
    shm->page_count = page_count;
    shm->refcount   = 0;
    shm->owns_pages = 0; // Borrowed pages — don't free on destroy
    shm->owner_pid  = 0;

    return shm;
}

uintptr_t shm_map(NevaThread* t, ShmRegion* shm, uint32_t handle) {
    if (!t || !t->address_space || !shm) return 0;

    // Find a free mapping slot
    int slot = -1;
    for (int i = 0; i < SHM_MAX_MAPPINGS; i++) {
        if (t->shm_mappings[i].handle == 0) {
            slot = i;
            break;
        }
    }
    if (slot < 0) return 0;

    // Pick a virtual address
    uintptr_t vaddr;
    if (t->shm_next_vaddr == 0) {
        t->shm_next_vaddr = USER_SHM_BASE;
    }
    vaddr = t->shm_next_vaddr;

    // Map all pages
    uint64_t mapping_flags = shm->owns_pages
        ? PTE_USER_SHM_RW : PTE_USER_DEVICE_RW;
    for (uint32_t i = 0; i < shm->page_count; i++) {
        int rc = mmu_map_page(t->address_space, vaddr + i * PAGE_SIZE,
                              shm->pages[i], mapping_flags);
        if (rc != 0) {
            // Rollback: unmap already-mapped pages
            for (uint32_t j = 0; j < i; j++) {
                mmu_unmap_page(t->address_space, vaddr + j * PAGE_SIZE);
            }
            return 0;
        }
    }

    // Track the mapping
    t->shm_mappings[slot].handle     = handle;
    t->shm_mappings[slot].vaddr      = vaddr;
    t->shm_mappings[slot].page_count = shm->page_count;

    // Advance next available VA
    t->shm_next_vaddr = vaddr + (uintptr_t)shm->page_count * PAGE_SIZE;

    // Increment refcount
    shm->refcount++;
    shm->owner_pid = t->id;

    return vaddr;
}

int shm_unmap(NevaThread* t, uint32_t handle) {
    if (!t || !t->address_space) return -1;
    if (handle == NEVA_INVALID_HANDLE) return -1;

    // Find the mapping
    ShmMapping* mapping = NULL;
    for (int i = 0; i < SHM_MAX_MAPPINGS; i++) {
        if (t->shm_mappings[i].handle == handle) {
            mapping = &t->shm_mappings[i];
            break;
        }
    }
    if (!mapping) return -1;

    // Resolve the ShmRegion object
    NevaObject* obj = process_handle_acquire_typed(
        t, handle, HANDLE_RIGHT_READ, NEVA_OBJECT_SHM, NULL);
    if (!obj) return -1;

    // Unmap pages from address space
    for (uint32_t i = 0; i < mapping->page_count; i++) {
        mmu_unmap_page(t->address_space, mapping->vaddr + i * PAGE_SIZE);
    }

    // Flush TLB for this ASID
    mmu_tlb_invalidate_asid(t->address_space->asid);

    // Decrement refcount if we can find the ShmRegion
    if (obj) {
        ShmRegion* shm = (ShmRegion*)obj;
        if (shm->refcount > 0) {
            shm->refcount--;
        }
    }

    // Clear the mapping slot
    mapping->handle     = 0;
    mapping->vaddr      = 0;
    mapping->page_count = 0;

    object_release(obj);
    return 0;
}
