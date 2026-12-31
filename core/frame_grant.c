#include "physical_access.h"
#include "frame_grant.h"

#include <stddef.h>

#include "handle.h"
#include "mmu.h"
#include "pager_object.h"
#include "pmm.h"
#include "thread.h"
#include "user_access.h"
#include "vm.h"
#include "vm_object.h"

extern void* kmalloc(size_t size);
extern void kfree(void* pointer);

static struct {
    _Alignas(64) uint64_t next_id;
#if __GCC_ATOMIC_LLONG_LOCK_FREE < 2
    SpinLock lock;
#endif
} g_frame_grant_identity = { .next_id = 1 };

static uint64_t allocate_frame_grant_id(void) {
#if __GCC_ATOMIC_LLONG_LOCK_FREE >= 2
    uint64_t id = __atomic_load_n(&g_frame_grant_identity.next_id, __ATOMIC_RELAXED);
    while (id != 0) {
        if (__atomic_compare_exchange_n(&g_frame_grant_identity.next_id, &id, id + 1U,
                                        1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            return id;
        }
    }
    return 0;
#else
    uint64_t irq = spinlock_acquire_irqsave(&g_frame_grant_identity.lock);
    uint64_t id = g_frame_grant_identity.next_id;
    if (g_frame_grant_identity.next_id != 0) g_frame_grant_identity.next_id++;
    spinlock_release(&g_frame_grant_identity.lock);
    spinlock_irq_restore(irq);
    return id;
#endif
}

static void zero_frame(uintptr_t physical_address) {
    uint64_t* words = physical_to_kernel(physical_address);
    for (size_t index = 0; index < USER_PAGE_SIZE / sizeof(uint64_t); index++) {
        words[index] = 0;
    }
}

static void frame_grant_destroy(NevaObject* base) {
    FrameGrant* grant = (FrameGrant*)base;
    if (grant->physical_address != 0) {
        (void)pmm_frame_release(grant->physical_address);
    }
    object_release(grant->vm_object ? &grant->vm_object->base : NULL);
    object_release(grant->pager ? &grant->pager->base : NULL);
    kfree(grant);
}

void frame_grant_get_info(FrameGrant* grant, NevaFrameGrantInfoV1* info) {
    if (!grant || !info) return;
    uint64_t irq_state = spinlock_acquire_irqsave(&grant->lock);
    *info = (NevaFrameGrantInfoV1){
        .magic = NEVA_FRAME_GRANT_MAGIC,
        .version = NEVA_PAGER_ABI_VERSION,
        .size = sizeof(*info),
        .flags = grant->writable ? 0 : FRAME_GRANT_FLAG_READ_ONLY,
        .frame_id = grant->frame_id,
        .fault_cookie = grant->fault_cookie,
        .object_id = grant->vm_object->object_id,
        .page_index = grant->page_index,
    };
    spinlock_release(&grant->lock);
    spinlock_irq_restore(irq_state);
}

static uint64_t frame_grant_rpc(NevaObject* base,
                                const NevaMessage* message) {
    if (!base || !message || !message->caller) {
        return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
    }
    FrameGrant* grant = (FrameGrant*)base;
    if (message->method == FRAME_GRANT_RPC_QUERY) {
        if (message->arg1 != sizeof(NevaFrameGrantInfoV1)
            || message->arg2 != 0) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaFrameGrantInfoV1 info;
        frame_grant_get_info(grant, &info);
        return copy_to_rpc(message, (uintptr_t)message->arg0,
                           &info, sizeof(info)) == 0
            ? NEVA_STATUS_OK : (uint64_t)(int64_t)NEVA_STATUS_FAULT;
    }
    if (message->arg0 != 0 || message->arg1 != 0 || message->arg2 != 0) {
        return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (message->method == FRAME_GRANT_RPC_MAP) {
        return (uint64_t)frame_grant_map(grant, message->caller);
    }
    if (message->method == FRAME_GRANT_RPC_UNMAP) {
        return (uint64_t)(int64_t)frame_grant_unmap(
            grant, message->caller);
    }
    return (uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED;
}

static const INevaObjectVTable frame_grant_vtable = {
    .destroy = frame_grant_destroy,
    .get_type = NULL,
    .rpc = frame_grant_rpc,
};

FrameGrant* frame_grant_create(PagerObject* pager, VmObject* object,
                               uint64_t fault_cookie,
                               uint64_t object_generation,
                               uint64_t page_index,
                               NevaStatus* status_out) {
    NevaStatus status = NEVA_STATUS_INVALID_ARGUMENT;
    if (!pager || !object || fault_cookie == 0 || object_generation == 0
        || page_index >= object->size_bytes / USER_PAGE_SIZE) {
        if (status_out) *status_out = status;
        return NULL;
    }
    if (object->pager != pager
        || (object->flags & VM_OBJECT_FLAG_PAGER_BACKED) == 0
        || object->pager_id != pager->pager_id) {
        if (status_out) *status_out = NEVA_STATUS_BAD_HANDLE;
        return NULL;
    }
    if (object->pager_generation != pager->generation
        || object_generation != object->generation) {
        if (status_out) *status_out = NEVA_STATUS_STALE;
        return NULL;
    }

    FrameGrant* grant = (FrameGrant*)kmalloc(sizeof(FrameGrant));
    if (!grant) {
        if (status_out) *status_out = NEVA_STATUS_NO_MEMORY;
        return NULL;
    }
    uintptr_t physical_address = pmm_alloc_user_page();
    if (physical_address == 0) {
        kfree(grant);
        if (status_out) *status_out = NEVA_STATUS_NO_MEMORY;
        return NULL;
    }
    zero_frame(physical_address);

    PagerObject* retained_pager = (PagerObject*)object_acquire(&pager->base);
    VmObject* retained_object = (VmObject*)object_acquire(&object->base);
    uint64_t object_irq_state = spinlock_acquire_irqsave(&object->lock);
    uint64_t pager_irq_state = spinlock_acquire_irqsave(&pager->lock);
    if (object->pager != pager || object->pager_id != pager->pager_id) {
        status = NEVA_STATUS_BAD_HANDLE;
    } else if (object_generation != object->generation
               || page_index >= object->size_bytes / USER_PAGE_SIZE
               || pager->generation != object->pager_generation) {
        status = NEVA_STATUS_STALE;
    } else {
        status = NEVA_STATUS_OK;
    }
    spinlock_release(&pager->lock);
    spinlock_irq_restore(pager_irq_state);
    spinlock_release(&object->lock);
    spinlock_irq_restore(object_irq_state);
    if (status != NEVA_STATUS_OK) {
        object_release(&retained_object->base);
        object_release(&retained_pager->base);
        (void)pmm_frame_release(physical_address);
        kfree(grant);
        if (status_out) *status_out = status;
        return NULL;
    }

    uint64_t frame_id = allocate_frame_grant_id();
    if (frame_id == 0) {
        object_release(&retained_object->base);
        object_release(&retained_pager->base);
        (void)pmm_frame_release(physical_address);
        kfree(grant);
        if (status_out) *status_out = NEVA_STATUS_LIMIT_REACHED;
        return NULL;
    }

    object_init_typed(&grant->base, &frame_grant_vtable,
                      NEVA_OBJECT_FRAME_GRANT);
    grant->pager = retained_pager;
    grant->vm_object = retained_object;
    grant->physical_address = physical_address;
    grant->frame_id = frame_id;
    grant->fault_cookie = fault_cookie;
    grant->object_generation = object_generation;
    grant->page_index = page_index;
    grant->writable = 1;
    if (status_out) *status_out = NEVA_STATUS_OK;
    return grant;
}

FrameGrant* frame_grant_create_resident(
        PagerObject* pager, VmObject* object,
        uint64_t dirty_generation, uint64_t object_generation,
        uint64_t page_index, uintptr_t physical_address,
        NevaStatus* status_out) {
    NevaStatus status = NEVA_STATUS_INVALID_ARGUMENT;
    if (!pager || !object || dirty_generation == 0 || object_generation == 0
        || physical_address == 0
        || page_index >= object->size_bytes / USER_PAGE_SIZE) {
        if (status_out) *status_out = status;
        return NULL;
    }
    if (object->pager != pager
        || (object->flags & VM_OBJECT_FLAG_PAGER_BACKED) == 0
        || object->pager_id != pager->pager_id) {
        if (status_out) *status_out = NEVA_STATUS_BAD_HANDLE;
        return NULL;
    }
    if (object->pager_generation != pager->generation
        || object_generation != object->generation) {
        if (status_out) *status_out = NEVA_STATUS_STALE;
        return NULL;
    }

    FrameGrant* grant = (FrameGrant*)kmalloc(sizeof(*grant));
    if (!grant) {
        if (status_out) *status_out = NEVA_STATUS_NO_MEMORY;
        return NULL;
    }
    if (pmm_frame_acquire(physical_address) < 0) {
        kfree(grant);
        if (status_out) *status_out = NEVA_STATUS_BAD_STATE;
        return NULL;
    }

    PagerObject* retained_pager = (PagerObject*)object_acquire(&pager->base);
    VmObject* retained_object = (VmObject*)object_acquire(&object->base);
    uint64_t object_irq_state = spinlock_acquire_irqsave(&object->lock);
    uint64_t pager_irq_state = spinlock_acquire_irqsave(&pager->lock);
    if (object->pager != pager || object->pager_id != pager->pager_id) {
        status = NEVA_STATUS_BAD_HANDLE;
    } else if (object_generation != object->generation
               || page_index >= object->size_bytes / USER_PAGE_SIZE
               || pager->generation != object->pager_generation) {
        status = NEVA_STATUS_STALE;
    } else {
        status = NEVA_STATUS_OK;
    }
    spinlock_release(&pager->lock);
    spinlock_irq_restore(pager_irq_state);
    spinlock_release(&object->lock);
    spinlock_irq_restore(object_irq_state);
    if (status != NEVA_STATUS_OK) {
        object_release(&retained_object->base);
        object_release(&retained_pager->base);
        (void)pmm_frame_release(physical_address);
        kfree(grant);
        if (status_out) *status_out = status;
        return NULL;
    }

    uint64_t frame_id = allocate_frame_grant_id();
    if (frame_id == 0) {
        object_release(&retained_object->base);
        object_release(&retained_pager->base);
        (void)pmm_frame_release(physical_address);
        kfree(grant);
        if (status_out) *status_out = NEVA_STATUS_LIMIT_REACHED;
        return NULL;
    }

    object_init_typed(&grant->base, &frame_grant_vtable,
                      NEVA_OBJECT_FRAME_GRANT);
    grant->pager = retained_pager;
    grant->vm_object = retained_object;
    grant->physical_address = physical_address;
    grant->frame_id = frame_id;
    grant->fault_cookie = dirty_generation;
    grant->object_generation = object_generation;
    grant->page_index = page_index;
    grant->writable = 0;
    if (status_out) *status_out = NEVA_STATUS_OK;
    return grant;
}

int64_t frame_grant_map(FrameGrant* grant, NevaThread* thread) {
    if (!grant || !thread || !thread->address_space) {
        return NEVA_STATUS_ACCESS_DENIED;
    }
    NevaObject* mapping_reference = object_acquire(&grant->base);
    AddressSpace* address_space = thread->address_space;
    NevaStatus status = vm_address_pin(&address_space->vm);
    if (status != NEVA_STATUS_OK) {
        object_release(mapping_reference);
        return status;
    }
    uint64_t grant_irq_state = spinlock_acquire_irqsave(&grant->lock);
    if (grant->terminal) {
        spinlock_release(&grant->lock);
        spinlock_irq_restore(grant_irq_state);
        vm_address_unpin(&address_space->vm);
        object_release(mapping_reference);
        return NEVA_STATUS_STALE;
    }
    if (grant->mapped_process_id != 0
        || thread->pager_grant_mapping.object != NULL) {
        spinlock_release(&grant->lock);
        spinlock_irq_restore(grant_irq_state);
        vm_address_unpin(&address_space->vm);
        object_release(mapping_reference);
        return NEVA_STATUS_BUSY;
    }

    uint64_t vm_irq_state = vm_address_lock(&address_space->vm);
    uintptr_t address = 0;
    status = vm_area_select_free_range(
        &address_space->vm.areas, USER_MMAP_BASE, USER_MMAP_TOP,
        USER_PAGE_SIZE, VM_SEARCH_BOTTOM_UP, &address);
    if (status != NEVA_STATUS_OK) goto out;

    VmAreaSpec area = {
        .start = address,
        .end = address + USER_PAGE_SIZE,
        .prot = grant->writable
            ? VM_PROT_READ | VM_PROT_WRITE : VM_PROT_READ,
        .max_prot = grant->writable
            ? VM_PROT_READ | VM_PROT_WRITE : VM_PROT_READ,
        .map_flags = VM_MAP_SHARED | VM_MAP_DONTFORK,
        .attributes = VM_AREA_LOCKED | VM_AREA_RESERVED,
        .kind = VM_AREA_PAGER,
        .object = mapping_reference,
        .owner_id = grant->frame_id,
    };
    status = vm_area_insert(&address_space->vm.areas, &area);
    if (status != NEVA_STATUS_OK) goto out;

    if (pmm_frame_pin(grant->physical_address) < 0) {
        (void)vm_area_remove_owned(
            &address_space->vm.areas, address, address + USER_PAGE_SIZE,
            VM_AREA_PAGER, grant->frame_id);
        status = NEVA_STATUS_BAD_STATE;
        goto out;
    }
    uint64_t pte_flags = grant->writable
        ? PTE_USER_VM_OBJECT_RW : PTE_USER_VM_OBJECT_RO;
    if (mmu_map_page(address_space, address, grant->physical_address,
                     pte_flags) < 0) {
        (void)pmm_frame_unpin(grant->physical_address);
        (void)vm_area_remove_owned(
            &address_space->vm.areas, address, address + USER_PAGE_SIZE,
            VM_AREA_PAGER, grant->frame_id);
        mmu_prune_empty_user_tables(
            address_space, address, address + USER_PAGE_SIZE);
        status = NEVA_STATUS_NO_MEMORY;
        goto out;
    }
    grant->mapped_address = address;
    grant->mapped_process_id = thread->id;
    thread->pager_grant_mapping.object = mapping_reference;
    thread->pager_grant_mapping.vaddr = address;
    thread->pager_grant_mapping.owner_id = grant->frame_id;

out:
    vm_address_unlock(&address_space->vm, vm_irq_state);
    spinlock_release(&grant->lock);
    spinlock_irq_restore(grant_irq_state);
    vm_address_unpin(&address_space->vm);
    if (status != NEVA_STATUS_OK) object_release(mapping_reference);
    return status == NEVA_STATUS_OK ? (int64_t)address : status;
}

NevaStatus frame_grant_unmap(FrameGrant* grant, NevaThread* thread) {
    if (!grant || !thread || !thread->address_space) {
        return NEVA_STATUS_ACCESS_DENIED;
    }
    AddressSpace* address_space = thread->address_space;
    NevaStatus status = vm_address_pin(&address_space->vm);
    if (status != NEVA_STATUS_OK) return status;
    uint64_t grant_irq_state = spinlock_acquire_irqsave(&grant->lock);
    if (grant->mapped_process_id == 0) {
        spinlock_release(&grant->lock);
        spinlock_irq_restore(grant_irq_state);
        vm_address_unpin(&address_space->vm);
        return NEVA_STATUS_NOT_FOUND;
    }
    if (grant->mapped_process_id != thread->id
        || thread->pager_grant_mapping.object != &grant->base
        || thread->pager_grant_mapping.vaddr != grant->mapped_address
        || thread->pager_grant_mapping.owner_id != grant->frame_id) {
        spinlock_release(&grant->lock);
        spinlock_irq_restore(grant_irq_state);
        vm_address_unpin(&address_space->vm);
        return NEVA_STATUS_ACCESS_DENIED;
    }

    uint64_t vm_irq_state = vm_address_lock(&address_space->vm);
    uintptr_t address = grant->mapped_address;
    int mapping_removed = 0;
    const VmArea* area = vm_area_find(&address_space->vm.areas, address);
    if (!area || area->start != address
        || area->end != address + USER_PAGE_SIZE
        || area->kind != VM_AREA_PAGER || area->object != &grant->base
        || area->owner_id != grant->frame_id) {
        status = NEVA_STATUS_STALE;
        goto out;
    }

    VmAreaRemoval removal = { 0 };
    status = vm_area_remove_owned_prepare(
        &address_space->vm.areas, address, address + USER_PAGE_SIZE,
        VM_AREA_PAGER, grant->frame_id, &removal);
    if (status != NEVA_STATUS_OK) goto out;
    if (mmu_unmap_page(address_space, address) != grant->physical_address) {
        vm_area_remove_cancel(&removal);
        status = NEVA_STATUS_BAD_STATE;
        goto out;
    }
    vm_area_remove_commit(&removal);
    mmu_prune_empty_user_tables(
        address_space, address, address + USER_PAGE_SIZE);
    if (pmm_frame_unpin(grant->physical_address) < 0) {
        status = NEVA_STATUS_BAD_STATE;
    }
    grant->mapped_address = 0;
    grant->mapped_process_id = 0;
    thread->pager_grant_mapping.object = NULL;
    thread->pager_grant_mapping.vaddr = 0;
    thread->pager_grant_mapping.owner_id = 0;
    mapping_removed = 1;

out:
    uintptr_t terminal_physical_address = 0;
    if (mapping_removed && grant->terminal
        && !grant->preserve_terminal_frame) {
        terminal_physical_address = grant->physical_address;
        grant->physical_address = 0;
    }
    vm_address_unlock(&address_space->vm, vm_irq_state);
    spinlock_release(&grant->lock);
    spinlock_irq_restore(grant_irq_state);
    vm_address_unpin(&address_space->vm);
    if (terminal_physical_address != 0
        && pmm_frame_release(terminal_physical_address) < 0) {
        status = NEVA_STATUS_BAD_STATE;
    }
    if (mapping_removed) object_release(&grant->base);
    return status;
}

NevaStatus frame_grant_revoke(FrameGrant* grant, NevaThread* mapped_thread,
                              NevaStatus terminal_status) {
    if (!grant || terminal_status == NEVA_STATUS_OK) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint64_t grant_irq_state = spinlock_acquire_irqsave(&grant->lock);
    if (grant->terminal) {
        spinlock_release(&grant->lock);
        spinlock_irq_restore(grant_irq_state);
        return NEVA_STATUS_STALE;
    }
    int mapped = grant->mapped_process_id != 0;
    if (mapped && mapped_thread
        && mapped_thread->id != grant->mapped_process_id) {
        spinlock_release(&grant->lock);
        spinlock_irq_restore(grant_irq_state);
        return NEVA_STATUS_ACCESS_DENIED;
    }
    grant->terminal = 1;
    grant->terminal_status = terminal_status;
    grant->preserve_terminal_frame = 0;
    spinlock_release(&grant->lock);
    spinlock_irq_restore(grant_irq_state);

    // A dying mapped owner cannot be lifecycle-pinned. Its external-map reaper
    // will unmap the now-terminal grant and release the frame before destroying
    // the address space.
    if (mapped && !mapped_thread) return NEVA_STATUS_OK;

    if (mapped) {
        NevaStatus status = frame_grant_unmap(grant, mapped_thread);
        if (status != NEVA_STATUS_OK) {
            grant_irq_state = spinlock_acquire_irqsave(&grant->lock);
            int concurrently_unmapped = status == NEVA_STATUS_NOT_FOUND
                && grant->mapped_process_id == 0;
            if (!concurrently_unmapped) {
                grant->terminal = 0;
                grant->terminal_status = 0;
            }
            spinlock_release(&grant->lock);
            spinlock_irq_restore(grant_irq_state);
            if (!concurrently_unmapped) return status;
        }
    }

    grant_irq_state = spinlock_acquire_irqsave(&grant->lock);
    uintptr_t physical_address = grant->physical_address;
    grant->physical_address = 0;
    spinlock_release(&grant->lock);
    spinlock_irq_restore(grant_irq_state);
    if (physical_address != 0
        && pmm_frame_release(physical_address) < 0) {
        return NEVA_STATUS_BAD_STATE;
    }
    return NEVA_STATUS_OK;
}

NevaStatus frame_grant_take_frame(FrameGrant* grant,
                                  NevaThread* mapped_thread,
                                  uintptr_t* physical_address_out) {
    if (!grant || !grant->writable
        || !physical_address_out || *physical_address_out != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint64_t grant_irq_state = spinlock_acquire_irqsave(&grant->lock);
    if (grant->terminal || grant->physical_address == 0) {
        spinlock_release(&grant->lock);
        spinlock_irq_restore(grant_irq_state);
        return NEVA_STATUS_STALE;
    }
    int mapped = grant->mapped_process_id != 0;
    if (mapped && (!mapped_thread
                   || mapped_thread->id != grant->mapped_process_id)) {
        spinlock_release(&grant->lock);
        spinlock_irq_restore(grant_irq_state);
        return NEVA_STATUS_ACCESS_DENIED;
    }
    grant->terminal = 1;
    grant->terminal_status = NEVA_STATUS_OK;
    grant->preserve_terminal_frame = 1;
    spinlock_release(&grant->lock);
    spinlock_irq_restore(grant_irq_state);

    if (mapped) {
        NevaStatus status = frame_grant_unmap(grant, mapped_thread);
        if (status != NEVA_STATUS_OK) {
            grant_irq_state = spinlock_acquire_irqsave(&grant->lock);
            int concurrently_unmapped = status == NEVA_STATUS_NOT_FOUND
                && grant->mapped_process_id == 0;
            if (!concurrently_unmapped) {
                grant->terminal = 0;
                grant->terminal_status = 0;
                grant->preserve_terminal_frame = 0;
            }
            spinlock_release(&grant->lock);
            spinlock_irq_restore(grant_irq_state);
            if (!concurrently_unmapped) return status;
        }
    }

    grant_irq_state = spinlock_acquire_irqsave(&grant->lock);
    uintptr_t physical_address = grant->physical_address;
    grant->physical_address = 0;
    grant->preserve_terminal_frame = 0;
    spinlock_release(&grant->lock);
    spinlock_irq_restore(grant_irq_state);
    if (physical_address == 0) return NEVA_STATUS_STALE;
    *physical_address_out = physical_address;
    return NEVA_STATUS_OK;
}

int frame_grant_is_terminal(FrameGrant* grant) {
    if (!grant) return 0;
    uint64_t irq_state = spinlock_acquire_irqsave(&grant->lock);
    int terminal = grant->terminal != 0;
    spinlock_release(&grant->lock);
    spinlock_irq_restore(irq_state);
    return terminal;
}

uint32_t frame_grant_mapped_process_id(FrameGrant* grant) {
    if (!grant) return 0;
    uint64_t irq_state = spinlock_acquire_irqsave(&grant->lock);
    uint32_t process_id = grant->mapped_process_id;
    spinlock_release(&grant->lock);
    spinlock_irq_restore(irq_state);
    return process_id;
}

void frame_grant_unmap_all(NevaThread* thread) {
    if (!thread || !thread->pager_grant_mapping.object) return;
    NevaObject* object = thread->pager_grant_mapping.object;
    if (object->type == NEVA_OBJECT_FRAME_GRANT) {
        (void)frame_grant_unmap((FrameGrant*)object, thread);
    }
}
