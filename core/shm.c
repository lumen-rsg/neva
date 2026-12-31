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
#include "physical_access.h"
#include "thread.h"
#include "debug.h"
#include "user_access.h"
#include "vm_failure.h"
#include <stdint.h>
#include <stddef.h>

extern void* kmalloc(size_t size);
extern void  kfree(void* ptr);

// USER_SHM_BASE must match ports/mmu.h definition
#ifndef USER_SHM_BASE
#define USER_SHM_BASE 0x0000000004000000ULL
#endif

// Maximum SHM region size: 2 MB (512 pages)
#define SHM_MAX_PAGES 512U

static void shm_zero_page(uintptr_t paddr) {
    uint64_t* words = (uint64_t*)physical_to_kernel(paddr);
    for (size_t i = 0; i < PAGE_SIZE / sizeof(uint64_t); i++) {
        words[i] = 0;
    }
}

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
    if (!self || !msg || !msg->caller) {
        return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (msg->method != SHM_RPC_QUERY) {
        return (uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED;
    }
    if (msg->arg1 != sizeof(NevaShmInfoV1)) {
        return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
    }
    // Fail closed to READ-only unless the caller proves exact handle rights via arg2.
    uint32_t rights = HANDLE_RIGHT_READ;
    if (msg->arg2 != 0) {
        if (msg->arg2 > UINT32_MAX) {
            return (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
        }
        uint32_t handle_rights = 0;
        NevaObject* obj = process_handle_acquire_typed(
            msg->caller, (neva_handle_t)msg->arg2, HANDLE_RIGHT_READ,
            NEVA_OBJECT_SHM, &handle_rights);
        if (!obj) {
            return (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
        }
        int matches = (obj == self);
        object_release(obj);
        if (!matches) {
            return (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
        }
        rights = handle_rights;
    }

    const ShmRegion* shm = (const ShmRegion*)self;
    NevaShmInfoV1 info = {
        .magic = NEVA_SHM_INFO_MAGIC,
        .version = NEVA_SHM_ABI_VERSION,
        .size = sizeof(info),
        .page_count = shm->page_count,
        .flags = shm->owns_pages ? NEVA_SHM_FLAG_OWNS_PAGES
                                 : NEVA_SHM_FLAG_DEVICE,
        .byte_size = (uint64_t)shm->page_count * PAGE_SIZE,
        .rights = rights,
        .reserved0 = 0,
    };
    return copy_to_rpc(msg, (uintptr_t)msg->arg0, &info, sizeof(info)) == 0
        ? (uint64_t)NEVA_STATUS_OK
        : (uint64_t)(int64_t)NEVA_STATUS_FAULT;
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
    // Bound check before rounding/division to prevent overflow and 64->32 truncation.
    if (size == 0 || size > (size_t)SHM_MAX_PAGES * PAGE_SIZE) {
        return NULL;
    }
    uint32_t page_count = (uint32_t)((size + PAGE_SIZE - 1U) / PAGE_SIZE);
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
            for (uint32_t j = 0; j < i; j++) {
                (void)pmm_frame_release(shm->pages[j]);
            }
            kfree(shm->pages);
            kfree(shm);
            return NULL;
        }
        // Scrub newly allocated user SHM frames to avoid leaking stale RAM.
        shm_zero_page(paddr);
        shm->pages[i] = paddr;
        (void)pmm_frame_set_kind(paddr, PMM_FRAME_SHM);
    }

    object_init_typed(&shm->base, &shm_vtable, NEVA_OBJECT_SHM);
    shm->page_count = page_count;
    shm->owns_pages = 1;

    return shm;
}

ShmRegion* shm_create_from_pages(uintptr_t* pages, uint32_t page_count) {
    if (!pages || page_count == 0 || page_count > SHM_MAX_PAGES) return NULL;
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

static int shm_pages_contiguous_2m(const uintptr_t* pages, uint32_t count) {
    if (count != 512U) return 0;
    uintptr_t base = pages[0];
    if ((base & ((1ULL << 21) - 1ULL)) != 0) return 0;
    for (uint32_t i = 1U; i < 512U; i++) {
        if (pages[i] != base + (uintptr_t)i * PAGE_SIZE) return 0;
    }
    return 1;
}

uintptr_t shm_map(NevaThread* t, ShmRegion* shm, uint32_t handle,
                  uint32_t rights) {
    t = thread_process_leader(t);
    if (!t || !t->address_space || !shm || handle == NEVA_INVALID_HANDLE) {
        return 0;
    }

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

    // Protect t->shm_mappings[] under as->vm.lock to eliminate multi-thread races.
    int slot = -1;
    for (int i = 0; i < SHM_MAX_MAPPINGS; i++) {
        if (t->shm_mappings[i].handle == 0) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        vm_address_unlock(&as->vm, irq_state);
        vm_address_unpin(&as->vm);
        object_release(&mapped_region->base);
        return 0;
    }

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

    // NV-H12 / VM-12: Map 2 MiB-aligned contiguous regions via a single PMD
    // block descriptor when eligible; otherwise batch 4 KiB page mappings.
    int map_rc = -1;
    if ((vaddr & ((1ULL << 21) - 1ULL)) == 0
        && shm_pages_contiguous_2m(shm->pages, shm->page_count)) {
        map_rc = mmu_map_user_block_2m(as, vaddr, shm->pages[0], mapping_flags);
    }
    if (map_rc != 0) {
        const VmArea* inserted_area = vm_area_find(&as->vm.areas, vaddr);
        map_rc = mmu_map_pages_batch(as, inserted_area, vaddr, shm->pages,
                                     shm->page_count, mapping_flags);
    }
    if (map_rc != 0) {
        mmu_prune_empty_user_tables(as, vaddr, end);
        (void)vm_area_remove_owned(&as->vm.areas, vaddr, end, kind, handle);
        vm_address_unlock(&as->vm, irq_state);
        vm_address_unpin(&as->vm);
        object_release(&mapped_region->base);
        return 0;
    }

    // Publish the mapping slot while still holding as->vm.lock.
    t->shm_mappings[slot].handle     = handle;
    t->shm_mappings[slot].vaddr      = vaddr;
    t->shm_mappings[slot].page_count = shm->page_count;
    t->shm_mappings[slot].region     = mapped_region;
    t->shm_mappings[slot].writable   = (uint8_t)writable;

    vm_address_unlock(&as->vm, irq_state);
    vm_address_unpin(&as->vm);
    return vaddr;
}

int shm_unmap(NevaThread* t, uint32_t handle) {
    t = thread_process_leader(t);
    if (!t || !t->address_space) return -1;
    if (handle == NEVA_INVALID_HANDLE) return -1;

    AddressSpace* as = t->address_space;
    if (vm_address_pin(&as->vm) != NEVA_STATUS_OK) return -1;
    uint64_t irq_state = vm_address_lock(&as->vm);

    ShmMapping* mapping = NULL;
    for (int i = 0; i < SHM_MAX_MAPPINGS; i++) {
        if (t->shm_mappings[i].handle == handle) {
            mapping = &t->shm_mappings[i];
            break;
        }
    }
    if (!mapping || !mapping->region) {
        vm_address_unlock(&as->vm, irq_state);
        vm_address_unpin(&as->vm);
        return -1;
    }

    ShmRegion* shm = mapping->region;
    VmAreaKind kind = shm->owns_pages ? VM_AREA_SHM : VM_AREA_DEVICE;
    uintptr_t vaddr = mapping->vaddr;
    uintptr_t end = vaddr + (uintptr_t)mapping->page_count * PAGE_SIZE;
    const VmArea* area = vm_area_find(&as->vm.areas, vaddr);
    if (!area || area->end < end || area->kind != kind
        || area->owner_id != mapping->handle) {
        vm_address_unlock(&as->vm, irq_state);
        vm_address_unpin(&as->vm);
        return -1;
    }

    VmAreaRemoval removal = { 0 };
    NevaStatus remove_status = vm_area_remove_owned_prepare(
        &as->vm.areas, vaddr, end, kind, mapping->handle, &removal);
    if (remove_status != NEVA_STATUS_OK) {
        vm_address_unlock(&as->vm, irq_state);
        vm_address_unpin(&as->vm);
        return -1;
    }
    mmu_unmap_range(as, vaddr, end);
    mmu_prune_empty_user_tables(as, vaddr, end);
    vm_area_remove_commit(&removal);

    // Clear the slot under as->vm.lock before releasing the object outside.
    mapping->handle     = 0;
    mapping->vaddr      = 0;
    mapping->page_count = 0;
    mapping->region     = NULL;
    mapping->writable   = 0;

    vm_address_unlock(&as->vm, irq_state);
    vm_address_unpin(&as->vm);

    object_release(&shm->base);
    return 0;
}

void shm_unmap_all(NevaThread* t) {
    if (!t || t->thread_group_leader != NULL || !t->address_space) return;
    AddressSpace* as = t->address_space;
    ShmRegion* to_release[SHM_MAX_MAPPINGS] = { 0 };
    uint32_t release_count = 0;
    if (vm_address_pin(&as->vm) != NEVA_STATUS_OK) return;
    uint64_t irq_state = vm_address_lock(&as->vm);
    for (int i = 0; i < SHM_MAX_MAPPINGS; i++) {
        ShmMapping* mapping = &t->shm_mappings[i];
        if (!mapping->region || mapping->handle == 0) continue;
        ShmRegion* shm = mapping->region;
        VmAreaKind kind = shm->owns_pages ? VM_AREA_SHM : VM_AREA_DEVICE;
        uintptr_t vaddr = mapping->vaddr;
        uintptr_t end = vaddr + (uintptr_t)mapping->page_count * PAGE_SIZE;
        const VmArea* area = vm_area_find(&as->vm.areas, vaddr);
        if (area && area->end >= end && area->kind == kind
            && area->owner_id == mapping->handle) {
            mmu_unmap_range(as, vaddr, end);
            mmu_prune_empty_user_tables(as, vaddr, end);
            (void)vm_area_remove_owned(&as->vm.areas, vaddr, end, kind,
                                       mapping->handle);
            mapping->handle     = 0;
            mapping->vaddr      = 0;
            mapping->page_count = 0;
            mapping->region     = NULL;
            mapping->writable   = 0;
            to_release[release_count++] = shm;
        }
    }
    vm_address_unlock(&as->vm, irq_state);
    vm_address_unpin(&as->vm);

    for (uint32_t i = 0; i < release_count; i++) {
        object_release(&to_release[i]->base);
    }
}
