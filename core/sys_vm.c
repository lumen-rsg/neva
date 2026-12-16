#include "sys_vm.h"

#include "handle.h"
#include "mmu.h"
#include "pmm.h"
#include "vm.h"
#include "vm_object.h"

int64_t sys_vm_mmap(NevaThread* current, uintptr_t hint, size_t length,
                    VmProt prot, uint32_t map_flags, uint32_t object_handle,
                    uint64_t offset) {
    uintptr_t rounded_length = 0;
    NevaStatus status = vm_mmap_validate(length, prot, map_flags,
                                         object_handle, offset,
                                         &rounded_length);
    if (status != NEVA_STATUS_OK) return status;
    if (!current || !current->address_space) return NEVA_STATUS_ACCESS_DENIED;

    VmObject* object = NULL;
    VmAreaBacking* backing = NULL;
    uint64_t object_generation = 0;
    VmProt maximum_protection = (map_flags & VM_MAP_PRIVATE) != 0
        ? (VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXEC)
        : (VM_PROT_READ | VM_PROT_WRITE);
    if ((map_flags & VM_MAP_ANONYMOUS) == 0) {
        uint32_t rights = 0;
        NevaObject* base = process_handle_acquire_typed(
            current, object_handle, HANDLE_RIGHT_READ,
            NEVA_OBJECT_VM_OBJECT, &rights);
        if (!base) return NEVA_STATUS_BAD_HANDLE;
        object = (VmObject*)base;

        uint64_t object_irq_state = spinlock_acquire_irqsave(&object->lock);
        uint64_t object_size = object->size_bytes;
        object_generation = object->generation;
        uint32_t object_flags = object->flags;
        maximum_protection = object->max_prot;
        spinlock_release(&object->lock);
        spinlock_irq_restore(object_irq_state);

        if ((object_flags & (VM_OBJECT_FLAG_PAGER_BACKED
                             | VM_OBJECT_FLAG_ANONYMOUS
                             | VM_OBJECT_FLAG_DEVICE_APERTURE)) == 0) {
            object_release(base);
            return NEVA_STATUS_NOT_SUPPORTED;
        }
        if ((object_flags & VM_OBJECT_FLAG_DEVICE_APERTURE) != 0
            && ((map_flags & VM_MAP_PRIVATE) != 0
                || (map_flags & VM_MAP_DONTFORK) == 0
                || (prot & VM_PROT_EXEC) != 0)) {
            object_release(base);
            return (prot & VM_PROT_EXEC) != 0
                ? NEVA_STATUS_ACCESS_DENIED : NEVA_STATUS_NOT_SUPPORTED;
        }
        if ((object_flags & VM_OBJECT_FLAG_ANONYMOUS) != 0
            && (map_flags & VM_MAP_PRIVATE) != 0
            && (prot & VM_PROT_WRITE) != 0) {
            object_release(base);
            return NEVA_STATUS_NOT_SUPPORTED;
        }
        if ((maximum_protection & VM_PROT_WRITE) != 0
            && (rights & HANDLE_RIGHT_WRITE) == 0) {
            maximum_protection = (VmProt)(maximum_protection & ~VM_PROT_WRITE);
        }
        if ((maximum_protection & VM_PROT_EXEC) != 0
            && (rights & HANDLE_RIGHT_EXECUTE_MAP) == 0) {
            maximum_protection = (VmProt)(maximum_protection & ~VM_PROT_EXEC);
        }
        if (((uint32_t)prot & ~(uint32_t)maximum_protection) != 0) {
            object_release(base);
            return NEVA_STATUS_ACCESS_DENIED;
        }
        if (offset > object_size || rounded_length > object_size - offset) {
            object_release(base);
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        backing = vm_object_mapping_backing_create_owned(object);
        if (!backing) {
            object_release(base);
            return NEVA_STATUS_NO_MEMORY;
        }
    }

    AddressSpace* as = current->address_space;
    status = vm_address_pin(&as->vm);
    if (status != NEVA_STATUS_OK) {
        vm_area_backing_discard(backing);
        return status;
    }

    uint64_t object_irq_state = object
        ? spinlock_acquire_irqsave(&object->lock) : 0;
    uint64_t irq_state = vm_address_lock(&as->vm);
    uintptr_t start = 0;
    if (object
        && (object->generation != object_generation
            || offset > object->size_bytes
            || rounded_length > object->size_bytes - offset)) {
        status = NEVA_STATUS_STALE;
        goto out;
    }
    status = vm_mmap_select_range(&as->vm.areas, hint, rounded_length,
                                  map_flags, &start);
    if (status != NEVA_STATUS_OK) goto out;

    VmAreaSpec area = {
        .start = start,
        .end = start + rounded_length,
        .prot = prot,
        .max_prot = maximum_protection,
        .map_flags = map_flags,
        .attributes = (!backing && (map_flags & VM_MAP_PRIVATE) != 0
                       && prot == VM_PROT_NONE)
            ? VM_AREA_UNCOMMITTED : 0,
        .kind = backing ? VM_AREA_VM_OBJECT : VM_AREA_ANONYMOUS,
        .object = object,
        .backing_offset = offset,
        .accounting = backing,
        // Separate calls retain distinct rollback and future unmap identity.
        .owner_id = start,
    };
    status = vm_area_insert(&as->vm.areas, &area);
    if (status != NEVA_STATUS_OK) goto out;

    vm_address_unlock(&as->vm, irq_state);
    if (object) {
        spinlock_release(&object->lock);
        spinlock_irq_restore(object_irq_state);
    }
    vm_address_unpin(&as->vm);
    return (int64_t)start;

out:
    vm_address_unlock(&as->vm, irq_state);
    if (object) {
        spinlock_release(&object->lock);
        spinlock_irq_restore(object_irq_state);
    }
    vm_address_unpin(&as->vm);
    vm_area_backing_discard(backing);
    return status;
}

NevaStatus sys_vm_munmap(NevaThread* current, uintptr_t address, size_t length) {
    uintptr_t end = 0;
    NevaStatus status = vm_mmap_arena_range(address, length, &end);
    if (status != NEVA_STATUS_OK) return status;
    if (!current || !current->address_space) return NEVA_STATUS_ACCESS_DENIED;

    AddressSpace* as = current->address_space;
    status = vm_address_pin(&as->vm);
    if (status != NEVA_STATUS_OK) return status;

    uint64_t irq_state = vm_address_lock(&as->vm);
    VmAreaRemoval removal = { 0 };
    status = vm_area_remove_prepare(&as->vm.areas, address, end, &removal);
    if (status != NEVA_STATUS_OK) goto out;

    (void)vm_fault_page_cancel_range(&as->vm, address, end);

    // Preparation makes both the following PTE release and metadata commit
    // non-failing. Iterate only published areas so large holes remain cheap.
    for (const VmArea* area = as->vm.areas.head;
         area && area->start < end; area = area->next) {
        if (area->end <= address) continue;
        uintptr_t unmap_start = area->start > address ? area->start : address;
        uintptr_t unmap_end = area->end < end ? area->end : end;
        if (as->vm.retained_count == 0U) {
            mmu_unmap_range(as, unmap_start, unmap_end);
        } else {
            for (uintptr_t va = unmap_start; va < unmap_end;
                 va += USER_PAGE_SIZE) {
                uintptr_t physical = vm_retained_take(&as->vm, va);
                if (physical != 0) {
                    vm_quota_dematerialize(&as->vm, va);
                    vm_quota_resident_release(&as->vm);
                    (void)pmm_frame_mapping_release(physical);
                } else {
                    (void)mmu_unmap_page(as, va);
                }
            }
        }
    }
    vm_area_remove_commit(&removal);
    mmu_prune_empty_user_tables(as, address, end);

out:
    vm_address_unlock(&as->vm, irq_state);
    vm_address_unpin(&as->vm);
    vm_area_backing_reap_deferred();
    return status;
}

NevaStatus sys_vm_mprotect(NevaThread* current, uintptr_t address,
                           size_t length, VmProt prot) {
    uintptr_t end = 0;
    NevaStatus status = vm_mprotect_range(address, length, &end);
    if (status != NEVA_STATUS_OK) return status;

    uint32_t prot_value = (uint32_t)prot;
    if ((prot_value & ~VM_PROT_MASK) != 0
        || ((prot_value & VM_PROT_WRITE) != 0
            && (prot_value & VM_PROT_READ) == 0)
        || ((prot_value & VM_PROT_EXEC) != 0
            && (prot_value & VM_PROT_READ) == 0)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if ((prot_value & (VM_PROT_WRITE | VM_PROT_EXEC))
        == (VM_PROT_WRITE | VM_PROT_EXEC)) {
        return NEVA_STATUS_ACCESS_DENIED;
    }
    if (!current || !current->address_space) return NEVA_STATUS_ACCESS_DENIED;

    AddressSpace* as = current->address_space;
    status = vm_address_pin(&as->vm);
    if (status != NEVA_STATUS_OK) return status;

    uint64_t irq_state = vm_address_lock(&as->vm);
    VmAreaProtection protection = { 0 };
    VmRetainedReservation retained = { 0 };
    status = vm_area_protect_prepare(&as->vm.areas, address, end, prot,
                                     &protection);
    if (status != NEVA_STATUS_OK) goto out;

    if (as->vm.retained_count == 0U && prot != VM_PROT_NONE) {
        vm_area_protect_commit(&protection);
        mmu_remap_private_range(as, address, end, prot);
        goto out;
    }

    size_t retain_count = 0;
    for (uintptr_t va = address; va < end; va += USER_PAGE_SIZE) {
        uintptr_t hidden = vm_retained_find(&as->vm, va);
        uintptr_t visible = mmu_get_physical(as, va);
        if (hidden != 0 && visible != 0) {
            status = NEVA_STATUS_FAULT;
            goto cancel_protection;
        }
        if (prot == VM_PROT_NONE && hidden == 0 && visible != 0) {
            retain_count++;
        }
    }
    status = vm_retained_reserve(retain_count, &retained);
    if (status != NEVA_STATUS_OK) goto cancel_protection;

    vm_area_protect_commit(&protection);
    for (uintptr_t va = address; va < end; va += USER_PAGE_SIZE) {
        uintptr_t hidden = vm_retained_find(&as->vm, va);
        uintptr_t visible = mmu_get_physical(as, va);
        if (prot == VM_PROT_NONE) {
            if (hidden != 0) continue;
            if (visible == 0) continue;
            uintptr_t physical = mmu_hide_private_page(as, va);
            (void)vm_retained_publish(&as->vm, &retained, va, physical);
        } else if (hidden != 0) {
            if ((prot & VM_PROT_EXEC) != 0) mmu_sync_instruction_page(hidden);
            (void)mmu_restore_private_page(as, va, hidden,
                                           mmu_private_page_flags(hidden,
                                                                  prot));
            (void)vm_retained_take(&as->vm, va);
        } else if (visible != 0) {
            if ((prot & VM_PROT_EXEC) != 0) mmu_sync_instruction_page(visible);
            (void)mmu_remap_page(as, va,
                                 mmu_private_page_flags(visible, prot));
        }
    }
    vm_retained_cancel(&retained);
    goto out;

cancel_protection:
    vm_area_protect_cancel(&protection);
    vm_retained_cancel(&retained);

out:
    vm_address_unlock(&as->vm, irq_state);
    vm_address_unpin(&as->vm);
    return status;
}

uint64_t sys_vm_sbrk(NevaThread* current, int64_t increment) {
    NevaThread* owner = thread_process_leader(current);
    if (!owner || !owner->address_space) return UINT64_MAX;
    if (increment == 0) return owner->brk_base;

    AddressSpace* as = owner->address_space;
    if (vm_address_pin(&as->vm) != NEVA_STATUS_OK) return UINT64_MAX;

    uint64_t irq_state = vm_address_lock(&as->vm);
    uintptr_t old_brk = owner->brk_base;
    uintptr_t new_brk = 0;
    if (vm_brk_adjust(old_brk, owner->brk_floor, owner->brk_limit,
                      increment, &new_brk) != NEVA_STATUS_OK) {
        vm_address_unlock(&as->vm, irq_state);
        vm_address_unpin(&as->vm);
        return UINT64_MAX;
    }

    uintptr_t old_page_end = (old_brk + USER_PAGE_SIZE - 1)
        & ~((uintptr_t)USER_PAGE_SIZE - 1);
    uintptr_t new_page_end = (new_brk + USER_PAGE_SIZE - 1)
        & ~((uintptr_t)USER_PAGE_SIZE - 1);

    if (new_page_end < old_page_end) {
        VmAreaRemoval removal = { 0 };
        NevaStatus status = vm_area_remove_owned_prepare(
            &as->vm.areas, new_page_end, old_page_end,
            VM_AREA_HEAP, VM_OWNER_HEAP, &removal);
        if (status != NEVA_STATUS_OK) {
            vm_address_unlock(&as->vm, irq_state);
            vm_address_unpin(&as->vm);
            return UINT64_MAX;
        }
        (void)vm_fault_page_cancel_range(&as->vm, new_page_end,
                                         old_page_end);
        if (as->vm.retained_count == 0U) {
            mmu_unmap_range(as, new_page_end, old_page_end);
        } else {
            for (uintptr_t va = new_page_end; va < old_page_end;
                 va += USER_PAGE_SIZE) {
                uintptr_t physical = vm_retained_take(&as->vm, va);
                if (physical != 0) {
                    vm_quota_dematerialize(&as->vm, va);
                    vm_quota_resident_release(&as->vm);
                    (void)pmm_frame_mapping_release(physical);
                } else {
                    (void)mmu_unmap_page(as, va);
                }
            }
        }
        mmu_prune_empty_user_tables(as, new_page_end, old_page_end);
        vm_area_remove_commit(&removal);
        owner->brk_base = new_brk;
        vm_address_unlock(&as->vm, irq_state);
        vm_address_unpin(&as->vm);
        return old_brk;
    }

    if (old_page_end < new_page_end) {
        VmAreaSpec heap = {
            .start = old_page_end,
            .end = new_page_end,
            .prot = VM_PROT_READ | VM_PROT_WRITE,
            .max_prot = VM_PROT_READ | VM_PROT_WRITE,
            .map_flags = VM_MAP_PRIVATE | VM_MAP_INHERIT,
            .attributes = VM_AREA_RESERVED,
            .kind = VM_AREA_HEAP,
            .owner_id = VM_OWNER_HEAP,
        };
        if (vm_area_insert(&as->vm.areas, &heap) != NEVA_STATUS_OK) {
            vm_address_unlock(&as->vm, irq_state);
            vm_address_unpin(&as->vm);
            return UINT64_MAX;
        }
    }

    owner->brk_base = new_brk;
    vm_address_unlock(&as->vm, irq_state);
    vm_address_unpin(&as->vm);
    return old_brk;
}
