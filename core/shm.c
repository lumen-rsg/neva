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
#include "vm_failure.h"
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
                (void)pmm_frame_release(shm->pages[i]);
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
        uintptr_t paddr = vm_failure_test_should_fail(VM_FAILURE_DATA_PAGE)
            ? 0 : pmm_alloc_user_page();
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
        (void)pmm_frame_set_kind(paddr, PMM_FRAME_SHM);
    }

    object_init_typed(&shm->base, &shm_vtable, NEVA_OBJECT_SHM);
    shm->page_count = page_count;
    shm->owns_pages = 1;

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
    shm->owns_pages = 0; // Borrowed pages — don't free on destroy

    return shm;
}

uintptr_t shm_map(NevaThread* t, ShmRegion* shm, uint32_t handle,
                  uint32_t rights) {
    t = thread_process_leader(t);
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

    if (shm->page_count == 0
        || shm->page_count > (USER_SHM_TOP - USER_SHM_BASE) / PAGE_SIZE) {
        return 0;
    }

    int writable = (rights & HANDLE_RIGHT_WRITE) != 0;
    uint64_t mapping_flags;
    VmAreaKind kind;
    if (shm->owns_pages) {
        mapping_flags = writable ? PTE_USER_SHM_RW : PTE_USER_SHM_RO;
        kind = VM_AREA_SHM;
    } else {
        if (!writable) return 0;
        mapping_flags = PTE_USER_DEVICE_RW;
        kind = VM_AREA_DEVICE;
    }

    ShmRegion* mapped_region = (ShmRegion*)object_acquire(&shm->base);
    if (!mapped_region) return 0;
    AddressSpace* as = t->address_space;
    if (vm_address_pin(&as->vm) != NEVA_STATUS_OK) {
        object_release(&mapped_region->base);
        return 0;
    }
    uint64_t irq_state = vm_address_lock(&as->vm);
    uintptr_t length = (uintptr_t)shm->page_count * PAGE_SIZE;
    uintptr_t vaddr = 0;
    if (vm_area_select_free_range(&as->vm.areas, USER_SHM_BASE,
                                  USER_SHM_TOP, length,
                                  VM_SEARCH_BOTTOM_UP, &vaddr)
        != NEVA_STATUS_OK) {
        vm_address_unlock(&as->vm, irq_state);
        vm_address_unpin(&as->vm);
        object_release(&mapped_region->base);
        return 0;
    }
    uintptr_t end = vaddr + length;
    VmAreaSpec spec = {
        .start = vaddr,
        .end = end,
        .prot = writable ? VM_PROT_READ | VM_PROT_WRITE : VM_PROT_READ,
        .max_prot = writable ? VM_PROT_READ | VM_PROT_WRITE : VM_PROT_READ,
        .map_flags = VM_MAP_SHARED | VM_MAP_DONTFORK,
        .attributes = VM_AREA_RESERVED,
        .kind = kind,
        .object = mapped_region,
        .owner_id = handle,
    };
    if (vm_area_insert(&as->vm.areas, &spec) != NEVA_STATUS_OK) {
        vm_address_unlock(&as->vm, irq_state);
        vm_address_unpin(&as->vm);
        object_release(&mapped_region->base);
        return 0;
    }

    VmAreaRemoval rollback = { 0 };
    if (vm_area_remove_owned_prepare(&as->vm.areas, vaddr, end,
                                     kind, handle, &rollback)
        != NEVA_STATUS_OK) {
        (void)vm_area_remove_owned(&as->vm.areas, vaddr, end, kind, handle);
        vm_address_unlock(&as->vm, irq_state);
        vm_address_unpin(&as->vm);
        object_release(&mapped_region->base);
        return 0;
    }

    // Map all pages only after the complete typed range is reserved.
    for (uint32_t i = 0; i < shm->page_count; i++) {
        int rc = mmu_map_page(as, vaddr + i * PAGE_SIZE,
                              shm->pages[i], mapping_flags);
        if (rc != 0) {
            for (uint32_t j = 0; j < i; j++) {
                (void)mmu_unmap_page(as, vaddr + j * PAGE_SIZE);
            }
            mmu_prune_empty_user_tables(as, vaddr, end);
            vm_area_remove_commit(&rollback);
            vm_address_unlock(&as->vm, irq_state);
            vm_address_unpin(&as->vm);
            object_release(&mapped_region->base);
            return 0;
        }
    }
    vm_area_remove_cancel(&rollback);
    vm_address_unlock(&as->vm, irq_state);
    vm_address_unpin(&as->vm);

    // Track the mapping
    t->shm_mappings[slot].handle     = handle;
    t->shm_mappings[slot].vaddr      = vaddr;
    t->shm_mappings[slot].page_count = shm->page_count;
    t->shm_mappings[slot].region     = mapped_region;
    t->shm_mappings[slot].writable   = (uint8_t)writable;

    return vaddr;
}

int shm_unmap(NevaThread* t, uint32_t handle) {
    t = thread_process_leader(t);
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

    AddressSpace* as = t->address_space;
    if (vm_address_pin(&as->vm) != NEVA_STATUS_OK) return -1;
    uint64_t irq_state = vm_address_lock(&as->vm);
    ShmRegion* shm = mapping->region;
    VmAreaKind kind = shm->owns_pages ? VM_AREA_SHM : VM_AREA_DEVICE;
    uintptr_t end = mapping->vaddr + (uintptr_t)mapping->page_count * PAGE_SIZE;
    const VmArea* area = vm_area_find(&as->vm.areas, mapping->vaddr);
    if (!area || area->end < end || area->kind != kind
        || area->owner_id != mapping->handle) {
        vm_address_unlock(&as->vm, irq_state);
        vm_address_unpin(&as->vm);
        return -1;
    }

    VmAreaRemoval removal = { 0 };
    NevaStatus remove_status = vm_area_remove_owned_prepare(
        &as->vm.areas, mapping->vaddr, end, kind, mapping->handle,
        &removal);
    if (remove_status != NEVA_STATUS_OK) {
        vm_address_unlock(&as->vm, irq_state);
        vm_address_unpin(&as->vm);
        return -1;
    }
    for (uint32_t i = 0; i < mapping->page_count; i++) {
        (void)mmu_unmap_page(as, mapping->vaddr + i * PAGE_SIZE);
    }
    mmu_prune_empty_user_tables(as, mapping->vaddr, end);
    vm_area_remove_commit(&removal);
    vm_address_unlock(&as->vm, irq_state);
    vm_address_unpin(&as->vm);

    // Clear the mapping slot
    mapping->handle     = 0;
    mapping->vaddr      = 0;
    mapping->page_count = 0;
    mapping->region     = NULL;
    mapping->writable   = 0;

    if (shm) object_release(&shm->base);
    return 0;
}

void shm_unmap_all(NevaThread* t) {
    if (!t || t->thread_group_leader != NULL || !t->address_space) return;
    for (int i = 0; i < SHM_MAX_MAPPINGS; i++) {
        ShmMapping* mapping = &t->shm_mappings[i];
        if (!mapping->region) continue;
        (void)shm_unmap(t, mapping->handle);
    }
}
