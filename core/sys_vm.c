#include "sys_vm.h"

#include "handle.h"
#include "mmu.h"
#include "pmm.h"
#include "vm.h"
#include "vm_object.h"

#ifndef NEVA_HOST_TEST
extern void vm_writeback_flush_if_last_writer(VmObject* object,
                                              uint64_t first_page,
                                              uint64_t page_count);
#endif

#define VM_UNPRIVILEGED_MAX_AREAS             1024U
#define VM_UNPRIVILEGED_MAX_UNCOMMITTED_AREAS 256U
#define VM_UNPRIVILEGED_MAX_RETAINED          1024U
#define VM_AREA_POOL_PRIVILEGED_RESERVE       (VM_GLOBAL_AREA_NODES / 4U)
#define VM_RETAINED_POOL_PRIVILEGED_RESERVE   16384U
#define VM_DIRTY_FLUSH_BATCH_MAX              16U

typedef struct {
    VmObject* object;
    uint64_t first_page;
    uint64_t page_count;
} VmDirtyFlushTarget;

typedef struct {
    VmDirtyFlushTarget items[VM_DIRTY_FLUSH_BATCH_MAX];
    uint32_t count;
} VmDirtyFlushList;

static void collect_dirty_shared_locked(const VmAreaMap* areas,
                                        uintptr_t start, uintptr_t end,
                                        VmDirtyFlushList* list) {
    if (!areas || !list || start >= end) return;
    for (const VmArea* area = vm_area_lower_bound(areas, start);
         area && area->start < end; area = area->next) {
        if (list->count >= VM_DIRTY_FLUSH_BATCH_MAX) break;
        if (area->kind != VM_AREA_VM_OBJECT
            || (area->map_flags & VM_MAP_SHARED) == 0
            || (area->prot & VM_PROT_WRITE) == 0
            || area->object == NULL) {
            continue;
        }
        VmObject* obj = (VmObject*)area->object;
        if (obj->pager == NULL
            || __atomic_load_n(&obj->dirty_pages, __ATOMIC_RELAXED) == 0U) {
            continue;
        }
        uintptr_t ov_start = area->start > start ? area->start : start;
        uintptr_t ov_end = area->end < end ? area->end : end;
        if (ov_start >= ov_end) continue;
        uint64_t first_page = (area->backing_offset
            + (uint64_t)(ov_start - area->start)) / USER_PAGE_SIZE;
        uint64_t page_count = (uint64_t)((ov_end - ov_start) / USER_PAGE_SIZE);
        list->items[list->count++] = (VmDirtyFlushTarget){
            .object = (VmObject*)object_acquire(&obj->base),
            .first_page = first_page,
            .page_count = page_count,
        };
    }
}

static void flush_dirty_shared_unlocked(VmDirtyFlushList* list) {
    if (!list) return;
    for (uint32_t i = 0U; i < list->count; i++) {
#ifndef NEVA_HOST_TEST
        vm_writeback_flush_if_last_writer(
            list->items[i].object, list->items[i].first_page,
            list->items[i].page_count);
#endif
        object_release(&list->items[i].object->base);
    }
    list->count = 0U;
}

static void unmap_vm_range_locked(AddressSpace* as, uintptr_t address,
                                  uintptr_t end);

static void drain_retained_range_locked(AddressSpace* as, uintptr_t start,
                                        uintptr_t end) {
    if (!vm_retained_has_in_range(&as->vm, start, end)) return;
    uint64_t demat_pages = 0;
    uint64_t resident_pages = 0;
    const VmArea* area_cursor = vm_area_lower_bound(&as->vm.areas, start);
    // Tally committed pages and restore commit credits BEFORE releasing any
    // resident frame back to PMM.
    for (const VmRetainedPage* page = as->vm.retained_pages;
         page; page = page->next) {
        if (page->state == VM_PAGE_RETAINED && page->physical_address != 0
            && page->virtual_address >= start
            && page->virtual_address < end) {
            uintptr_t va = page->virtual_address;
            const VmArea* area = (area_cursor && va >= area_cursor->start
                                  && va < area_cursor->end)
                ? area_cursor : vm_area_find(&as->vm.areas, va);
            if (area && vm_area_counts_commit(area)) demat_pages++;
        }
    }
    if (demat_pages != 0) vm_quota_dematerialize_batch(&as->vm, demat_pages);

    VmRetainedPage* page = as->vm.retained_pages;
    while (page) {
        VmRetainedPage* next = page->next;
        if (page->state == VM_PAGE_RETAINED
            && page->virtual_address >= start
            && page->virtual_address < end) {
            uintptr_t va = page->virtual_address;
            uintptr_t physical = vm_retained_take(&as->vm, va);
            if (physical != 0) {
                resident_pages++;
                (void)pmm_frame_mapping_release(physical);
            }
        }
        page = next;
    }
    if (resident_pages != 0) {
        vm_quota_resident_release_batch(&as->vm, resident_pages);
    }
}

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
        uint32_t object_seals = object->seals;
        uint8_t object_revoked = object->revoked;
        maximum_protection = object->max_prot;
        spinlock_release(&object->lock);
        spinlock_irq_restore(object_irq_state);

        if (object_revoked) {
            object_release(base);
            return NEVA_STATUS_STALE;
        }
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
        // NV-H11: Allow private copy-on-write writable mappings of readable
        // non-device VMOs (including read-only pager/executable VMOs for ldso
        // .data segments), while strictly preserving W^X (never R|W|X).
        if ((map_flags & VM_MAP_PRIVATE) != 0
            && (object_flags & VM_OBJECT_FLAG_DEVICE_APERTURE) == 0
            && (maximum_protection & VM_PROT_READ) != 0) {
            if ((prot & VM_PROT_WRITE) != 0) {
                maximum_protection = (VmProt)(VM_PROT_READ | VM_PROT_WRITE);
            } else if ((maximum_protection & VM_PROT_EXEC) == 0) {
                maximum_protection = (VmProt)(maximum_protection | VM_PROT_WRITE);
            }
        }
        if ((object_seals & VM_OBJECT_SEAL_WRITE) != 0
            && (map_flags & VM_MAP_SHARED) != 0) {
            maximum_protection = (VmProt)(maximum_protection & ~VM_PROT_WRITE);
        }
        if ((maximum_protection & VM_PROT_WRITE) != 0
            && (rights & HANDLE_RIGHT_WRITE) == 0
            && (map_flags & VM_MAP_SHARED) != 0) {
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

    int fixed_overwrite = (map_flags & VM_MAP_FIXED) != 0
        && (map_flags & VM_MAP_FIXED_NOREPLACE) == 0;
    uint32_t stored_map_flags = map_flags & ~VM_MAP_FIXED;
    VmDirtyFlushList dirty_flushes = { 0 };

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
        && (object->revoked
            || object->generation != object_generation
            || offset > object->size_bytes
            || rounded_length > object->size_bytes - offset)) {
        status = NEVA_STATUS_STALE;
        goto out;
    }
    if (object && (map_flags & VM_MAP_SHARED) != 0
        && (prot & VM_PROT_WRITE) != 0) {
        if ((object->seals & VM_OBJECT_SEAL_WRITE) != 0) {
            status = NEVA_STATUS_ACCESS_DENIED;
            goto out;
        }
        if (object->sealing_write) {
            status = NEVA_STATUS_BUSY;
            goto out;
        }
    }
    uint32_t area_attributes = (!backing && (map_flags & VM_MAP_PRIVATE) != 0
                                && prot == VM_PROT_NONE)
        ? VM_AREA_UNCOMMITTED : 0;
    int unprivileged = thread_cred_snapshot(current).euid != 0U;

    if (fixed_overwrite) {
        if (hint == 0 || (hint & (USER_PAGE_SIZE - 1U)) != 0
            || hint > UINTPTR_MAX - rounded_length
            || vm_layout_classify(hint, hint + rounded_length)
                   != VM_LAYOUT_MMAP_ARENA) {
            status = NEVA_STATUS_INVALID_ARGUMENT;
            goto out;
        }
        start = hint;
        VmAreaSpec area = {
            .start = start,
            .end = start + rounded_length,
            .prot = prot,
            .max_prot = maximum_protection,
            .map_flags = stored_map_flags,
            .attributes = area_attributes,
            .kind = backing ? VM_AREA_VM_OBJECT : VM_AREA_ANONYMOUS,
            .object = object,
            .backing_offset = offset,
            .accounting = backing,
            .owner_id = start,
        };
        VmAreaReplace replace = { 0 };
        status = vm_area_replace_prepare(
            &as->vm.areas, &area, 0, 0, 0, &replace);
        if (status != NEVA_STATUS_OK) goto out;
        // Backing ownership transferred to replace (ref_count incremented).
        backing = NULL;
        if (unprivileged) {
            int64_t final_areas = (int64_t)as->vm.areas.area_count
                + (int64_t)replace.net_area_delta;
            int64_t final_uncommitted = (int64_t)as->vm.areas.uncommitted_count
                + (int64_t)replace.net_uncommitted_delta;
            if ((replace.net_area_delta > 0
                 && (final_areas > (int64_t)VM_UNPRIVILEGED_MAX_AREAS
                     || vm_area_pool_available()
                            <= VM_AREA_POOL_PRIVILEGED_RESERVE))
                || (replace.net_uncommitted_delta > 0
                    && final_uncommitted
                           > (int64_t)VM_UNPRIVILEGED_MAX_UNCOMMITTED_AREAS)) {
                vm_area_replace_cancel(&replace);
                status = NEVA_STATUS_QUOTA_EXCEEDED;
                goto out;
            }
        }
        if (mmu_prepare_split_range(as, start, start + rounded_length) < 0) {
            vm_area_replace_cancel(&replace);
            status = NEVA_STATUS_NO_MEMORY;
            goto out;
        }
        collect_dirty_shared_locked(
            &as->vm.areas, start, start + rounded_length, &dirty_flushes);
        unmap_vm_range_locked(as, start, start + rounded_length);
        vm_area_replace_commit(&replace);
        mmu_prune_empty_user_tables(as, start, start + rounded_length);

        vm_address_unlock(&as->vm, irq_state);
        if (object) {
            spinlock_release(&object->lock);
            spinlock_irq_restore(object_irq_state);
        }
        vm_address_unpin(&as->vm);
        vm_area_backing_reap_deferred();
        flush_dirty_shared_unlocked(&dirty_flushes);
        return (int64_t)start;
    }

    if (unprivileged) {
        if (as->vm.areas.area_count >= VM_UNPRIVILEGED_MAX_AREAS
            || vm_area_pool_available() <= VM_AREA_POOL_PRIVILEGED_RESERVE) {
            status = NEVA_STATUS_QUOTA_EXCEEDED;
            goto out;
        }
        if ((area_attributes & VM_AREA_UNCOMMITTED) != 0
            && as->vm.areas.uncommitted_count
                   >= VM_UNPRIVILEGED_MAX_UNCOMMITTED_AREAS) {
            status = NEVA_STATUS_QUOTA_EXCEEDED;
            goto out;
        }
    }
    status = vm_mmap_select_range(&as->vm.areas, hint, rounded_length,
                                  stored_map_flags, &start);
    if (status != NEVA_STATUS_OK) goto out;

    VmAreaSpec area = {
        .start = start,
        .end = start + rounded_length,
        .prot = prot,
        .max_prot = maximum_protection,
        .map_flags = stored_map_flags,
        .attributes = area_attributes,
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
    vm_area_backing_reap_deferred();
    return status;
}

static void unmap_vm_range_locked(AddressSpace* as, uintptr_t address,
                                  uintptr_t end) {
    (void)vm_fault_page_cancel_range(&as->vm, address, end);

    // Preparation makes both the following PTE release and metadata commit
    // non-failing. Start at lower_bound so large holes remain cheap.
    for (const VmArea* area = vm_area_lower_bound(&as->vm.areas, address);
         area && area->start < end; area = area->next) {
        uintptr_t unmap_start = area->start > address ? area->start : address;
        uintptr_t unmap_end = area->end < end ? area->end : end;
        drain_retained_range_locked(as, unmap_start, unmap_end);
        mmu_unmap_range(as, unmap_start, unmap_end);
    }
}

NevaStatus sys_vm_munmap(NevaThread* current, uintptr_t address, size_t length) {
    uintptr_t end = 0;
    NevaStatus status = vm_mmap_arena_range(address, length, &end);
    if (status != NEVA_STATUS_OK) return status;
    if (!current || !current->address_space) return NEVA_STATUS_ACCESS_DENIED;

    AddressSpace* as = current->address_space;
    status = vm_address_pin(&as->vm);
    if (status != NEVA_STATUS_OK) return status;

    VmDirtyFlushList dirty_flushes = { 0 };
    uint64_t irq_state = vm_address_lock(&as->vm);
    VmAreaRemoval removal = { 0 };
    status = vm_area_remove_prepare(&as->vm.areas, address, end, &removal);
    if (status != NEVA_STATUS_OK) goto out;
    if (mmu_prepare_split_range(as, address, end) < 0) {
        vm_area_remove_cancel(&removal);
        status = NEVA_STATUS_NO_MEMORY;
        goto out;
    }

    collect_dirty_shared_locked(&as->vm.areas, address, end, &dirty_flushes);
    unmap_vm_range_locked(as, address, end);
    vm_area_remove_commit(&removal);
    mmu_prune_empty_user_tables(as, address, end);

out:
    vm_address_unlock(&as->vm, irq_state);
    vm_address_unpin(&as->vm);
    vm_area_backing_reap_deferred();
    flush_dirty_shared_unlocked(&dirty_flushes);
    return status;
}

static int area_has_private_pages(const VmArea* area) {
    if (area->kind != VM_AREA_VM_OBJECT) return 1;
    if ((area->map_flags & VM_MAP_PRIVATE) == 0) return 0;
    const VmObject* obj = (const VmObject*)area->object;
    return !obj || (obj->flags & VM_OBJECT_FLAG_DEVICE_APERTURE) == 0;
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

    int has_vm_object = 0;
    for (const VmArea* area = vm_area_lower_bound(&as->vm.areas, address);
         area && area->start < end; area = area->next) {
        if (area->kind == VM_AREA_VM_OBJECT) {
            has_vm_object = 1;
            const VmObject* obj = (const VmObject*)area->object;
            if (obj) {
                if (__atomic_load_n(&obj->revoked, __ATOMIC_ACQUIRE)) {
                    status = NEVA_STATUS_STALE;
                    goto cancel_protection;
                }
                if ((area->map_flags & VM_MAP_SHARED) != 0
                    && (prot & VM_PROT_WRITE) != 0) {
                    if ((__atomic_load_n(&obj->seals, __ATOMIC_ACQUIRE)
                         & VM_OBJECT_SEAL_WRITE) != 0) {
                        status = NEVA_STATUS_ACCESS_DENIED;
                        goto cancel_protection;
                    }
                    if (__atomic_load_n(&obj->sealing_write, __ATOMIC_ACQUIRE)
                        != 0) {
                        status = NEVA_STATUS_BUSY;
                        goto cancel_protection;
                    }
                }
            }
        }
    }

    if (has_vm_object && mmu_prepare_split_range(as, address, end) < 0) {
        status = NEVA_STATUS_NO_MEMORY;
        goto cancel_protection;
    }

    int has_retained_in_range = vm_retained_has_in_range(&as->vm, address, end);
    if (!has_retained_in_range && prot != VM_PROT_NONE) {
        if (has_vm_object) {
            (void)vm_fault_page_cancel_range(&as->vm, address, end);
            for (const VmArea* area = vm_area_lower_bound(&as->vm.areas,
                                                          address);
                 area && area->start < end; area = area->next) {
                if (area->kind != VM_AREA_VM_OBJECT) continue;
                uintptr_t slice_start = area->start > address
                    ? area->start : address;
                uintptr_t slice_end = area->end < end ? area->end : end;
                mmu_unmap_vmo_only_range(as, slice_start, slice_end);
            }
        }
        vm_area_protect_commit(&protection);
        mmu_remap_private_range(as, address, end, prot);
        goto out;
    }

    size_t retain_count = 0;
    uintptr_t prepared_end = address;
    for (const VmArea* area = vm_area_lower_bound(&as->vm.areas, address);
         area && area->start < end; area = area->next) {
        if (!area_has_private_pages(area)) continue;
        uintptr_t slice_start = area->start > address ? area->start : address;
        uintptr_t slice_end = area->end < end ? area->end : end;
        if (prot == VM_PROT_NONE) {
#if !defined(NEVA_HOST_TEST) && (MMU_VA_BITS == 48)
            size_t slice_count = 0;
            if (mmu_count_private_pages_range(as, slice_start, slice_end,
                                              &slice_count) < 0) {
                status = NEVA_STATUS_FAULT;
                goto cancel_protection;
            }
            retain_count += slice_count;
#else
            for (uintptr_t va = slice_start; va < slice_end;
                 va += USER_PAGE_SIZE) {
                uintptr_t hidden = vm_retained_find(&as->vm, va);
                uintptr_t visible = mmu_get_physical(as, va);
                if (hidden != 0 && visible != 0) {
                    status = NEVA_STATUS_FAULT;
                    goto cancel_protection;
                }
                if (hidden == 0 && visible != 0) retain_count++;
            }
#endif
        } else if (has_retained_in_range) {
            for (const VmRetainedPage* page = as->vm.retained_pages; page;
                 page = page->next) {
                if (page->state != VM_PAGE_RETAINED
                    || page->virtual_address < slice_start
                    || page->virtual_address >= slice_end) {
                    continue;
                }
                uintptr_t va = page->virtual_address;
                if (mmu_get_physical(as, va) != 0) {
                    if (prepared_end > address) {
                        mmu_prune_empty_user_tables(as, address, prepared_end);
                    }
                    status = NEVA_STATUS_FAULT;
                    goto cancel_protection;
                }
                if (mmu_prepare_user_tables(as, va, va + USER_PAGE_SIZE) < 0) {
                    if (prepared_end > address) {
                        mmu_prune_empty_user_tables(as, address, prepared_end);
                    }
                    status = NEVA_STATUS_NO_MEMORY;
                    goto cancel_protection;
                }
                if (va + USER_PAGE_SIZE > prepared_end) {
                    prepared_end = va + USER_PAGE_SIZE;
                }
            }
        }
    }
    if (thread_cred_snapshot(current).euid != 0U && retain_count > 0) {
        if (as->vm.retained_count + retain_count > VM_UNPRIVILEGED_MAX_RETAINED
            || vm_retained_pool_available()
                   <= retain_count + VM_RETAINED_POOL_PRIVILEGED_RESERVE) {
            status = NEVA_STATUS_QUOTA_EXCEEDED;
            goto cancel_protection;
        }
    }
    status = vm_retained_reserve(retain_count, &retained);
    if (status != NEVA_STATUS_OK) {
        if (prepared_end > address) {
            mmu_prune_empty_user_tables(as, address, prepared_end);
        }
        goto cancel_protection;
    }

    if (has_vm_object) {
        (void)vm_fault_page_cancel_range(&as->vm, address, end);
        for (const VmArea* area = vm_area_lower_bound(&as->vm.areas, address);
             area && area->start < end; area = area->next) {
            if (area->kind != VM_AREA_VM_OBJECT) continue;
            uintptr_t slice_start = area->start > address
                ? area->start : address;
            uintptr_t slice_end = area->end < end ? area->end : end;
            mmu_unmap_vmo_only_range(as, slice_start, slice_end);
        }
    }

    vm_area_protect_commit(&protection);
    for (const VmArea* area = vm_area_lower_bound(&as->vm.areas, address);
         area && area->start < end; area = area->next) {
        if (!area_has_private_pages(area)) continue;
        uintptr_t slice_start = area->start > address ? area->start : address;
        uintptr_t slice_end = area->end < end ? area->end : end;
        if (prot == VM_PROT_NONE) {
#if !defined(NEVA_HOST_TEST) && (MMU_VA_BITS == 48)
            mmu_hide_private_range(as, slice_start, slice_end, &retained);
#else
            for (uintptr_t va = slice_start; va < slice_end;
                 va += USER_PAGE_SIZE) {
                if (vm_retained_find(&as->vm, va) != 0) continue;
                if (mmu_get_physical(as, va) == 0) continue;
                uintptr_t physical = mmu_hide_private_page(as, va);
                (void)vm_retained_publish(&as->vm, &retained, va, physical);
            }
#endif
        } else {
            mmu_remap_private_range(as, slice_start, slice_end, prot);
            if (vm_retained_has_in_range(&as->vm, slice_start, slice_end)) {
#if !defined(NEVA_HOST_TEST) && (MMU_VA_BITS == 48)
                mmu_restore_private_range(as, slice_start, slice_end, prot);
#else
                for (uintptr_t va = slice_start; va < slice_end;
                     va += USER_PAGE_SIZE) {
                    uintptr_t hidden = vm_retained_find(&as->vm, va);
                    if (hidden == 0) continue;
                    if ((prot & VM_PROT_EXEC) != 0) {
                        mmu_sync_instruction_page(hidden);
                    }
                    if (mmu_restore_private_page(
                            as, va, hidden,
                            mmu_private_page_flags(hidden, prot)) == 0) {
                        (void)vm_retained_take(&as->vm, va);
                    }
                }
#endif
            }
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
    vm_area_backing_reap_deferred();
    return status;
}

NevaStatus sys_vm_madvise(NevaThread* current, uintptr_t address,
                          size_t length, uint32_t advice) {
    uintptr_t end = 0;
    NevaStatus status = vm_mprotect_range(address, length, &end);
    if (status != NEVA_STATUS_OK) return status;
    if (!current || !current->address_space) return NEVA_STATUS_ACCESS_DENIED;
    if (advice == VM_MADV_NORMAL) return NEVA_STATUS_OK;
    if (advice != VM_MADV_DONTNEED) return NEVA_STATUS_NOT_SUPPORTED;

    AddressSpace* as = current->address_space;
    status = vm_address_pin(&as->vm);
    if (status != NEVA_STATUS_OK) return status;

    uint64_t irq_state = vm_address_lock(&as->vm);
    uintptr_t covered = address;
    for (const VmArea* area = vm_area_lower_bound(&as->vm.areas, address);
         area && covered < end; area = area->next) {
        if (area->start > covered) {
            status = NEVA_STATUS_NOT_FOUND;
            goto out;
        }
        if ((area->attributes & VM_AREA_LOCKED) != 0
            || area->kind == VM_AREA_GUARD || area->kind == VM_AREA_SHM
            || area->kind == VM_AREA_IPC_WINDOW || area->kind == VM_AREA_DEVICE
            || area->kind == VM_AREA_PAGER
            || area->kind == VM_AREA_TRAMPOLINE) {
            status = NEVA_STATUS_ACCESS_DENIED;
            goto out;
        }
        covered = area->end < end ? area->end : end;
    }
    if (covered != end) {
        status = NEVA_STATUS_NOT_FOUND;
        goto out;
    }
    if (mmu_prepare_split_range(as, address, end) < 0) {
        status = NEVA_STATUS_NO_MEMORY;
        goto out;
    }

    for (const VmArea* area = vm_area_lower_bound(&as->vm.areas, address);
         area && area->start < end; area = area->next) {
        // Discard resident private anonymous/heap frames back to PMM.
        // Shared and object/image mappings remain untouched (safe advisory no-op).
        if ((area->kind != VM_AREA_ANONYMOUS && area->kind != VM_AREA_HEAP)
            || (area->map_flags & VM_MAP_PRIVATE) == 0) {
            continue;
        }
        uintptr_t slice_start = area->start > address ? area->start : address;
        uintptr_t slice_end = area->end < end ? area->end : end;
        (void)vm_fault_page_cancel_range(&as->vm, slice_start, slice_end);
        drain_retained_range_locked(as, slice_start, slice_end);
        mmu_unmap_range(as, slice_start, slice_end);
        mmu_prune_empty_user_tables(as, slice_start, slice_end);
    }

out:
    vm_address_unlock(&as->vm, irq_state);
    vm_address_unpin(&as->vm);
    return status;
}

static NevaStatus mremap_try_grow_in_place_locked(
        VmAreaMap* areas, const VmArea* area, uintptr_t old_address,
        uintptr_t old_end, uintptr_t rounded_new_len,
        uint64_t sub_offset) {
    uintptr_t in_place_end = 0;
    NevaStatus status = vm_mmap_arena_range(
        old_address, rounded_new_len, &in_place_end);
    if (status != NEVA_STATUS_OK) return NEVA_STATUS_ALREADY_EXISTS;

    VmAreaSpec tail = {
        .start = old_end,
        .end = in_place_end,
        .backing_offset = area->object
            ? (sub_offset + (uint64_t)(old_end - old_address)) : 0,
        .prot = area->prot,
        .max_prot = area->max_prot,
        .map_flags = area->map_flags & ~VM_MAP_FIXED_NOREPLACE,
        .attributes = area->attributes,
        .kind = area->kind,
        .object = area->object,
        .accounting = area->accounting,
        .owner_id = area->owner_id,
    };
    return vm_area_insert(areas, &tail);
}

int64_t sys_vm_mremap(NevaThread* current, uintptr_t old_address,
                      size_t old_length, size_t new_length, uint32_t flags,
                      uintptr_t new_address) {
    if ((flags & ~NEVA_MREMAP_FLAGS_MASK) != 0
        || ((flags & NEVA_MREMAP_FIXED) != 0
            && (flags & NEVA_MREMAP_MAYMOVE) == 0)
        || old_length == 0 || new_length == 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }

    uintptr_t old_end = 0;
    NevaStatus status = vm_mmap_arena_range(old_address, old_length, &old_end);
    if (status != NEVA_STATUS_OK) return status;
    uintptr_t rounded_old_len = old_end - old_address;

    uintptr_t rounded_new_len = 0;
    status = vm_range_from_length(0, new_length, &rounded_new_len);
    if (status != NEVA_STATUS_OK) return status;
    if (rounded_new_len > USER_MMAP_TOP - USER_MMAP_BASE) {
        return NEVA_STATUS_NO_MEMORY;
    }

    if ((flags & NEVA_MREMAP_FIXED) != 0) {
        uintptr_t fixed_new_end = 0;
        status = vm_mmap_arena_range(
            new_address, rounded_new_len, &fixed_new_end);
        if (status != NEVA_STATUS_OK) return status;
        if (fixed_new_end > old_address && new_address < old_end) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
    }
    if (!current || !current->address_space) return NEVA_STATUS_ACCESS_DENIED;

    AddressSpace* as = current->address_space;
    if ((flags & NEVA_MREMAP_FIXED) == 0 && rounded_new_len <= rounded_old_len) {
        status = vm_address_pin(&as->vm);
        if (status != NEVA_STATUS_OK) return status;
        uint64_t irq_state = vm_address_lock(&as->vm);
        const VmArea* area = vm_area_find(&as->vm.areas, old_address);
        if (!area || (area->attributes & VM_AREA_RESERVED) != 0
            || old_address < area->start || old_end > area->end) {
            vm_address_unlock(&as->vm, irq_state);
            vm_address_unpin(&as->vm);
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        vm_address_unlock(&as->vm, irq_state);
        vm_address_unpin(&as->vm);
        if (rounded_new_len == rounded_old_len) return (int64_t)old_address;
        status = sys_vm_munmap(current, old_address + rounded_new_len,
                               rounded_old_len - rounded_new_len);
        return status == NEVA_STATUS_OK
            ? (int64_t)old_address : (int64_t)status;
    }

    status = vm_address_pin(&as->vm);
    if (status != NEVA_STATUS_OK) return status;

    uint64_t irq_state = vm_address_lock(&as->vm);
    const VmArea* area = vm_area_find(&as->vm.areas, old_address);
    if (!area || (area->attributes & VM_AREA_RESERVED) != 0
        || old_address < area->start || old_end > area->end) {
        vm_address_unlock(&as->vm, irq_state);
        vm_address_unpin(&as->vm);
        return NEVA_STATUS_INVALID_ARGUMENT;
    }

    if (area->kind == VM_AREA_ANONYMOUS
        && (area->map_flags & VM_MAP_PRIVATE) != 0) {
        if ((flags & NEVA_MREMAP_FIXED) == 0) {
            NevaStatus grow_st = mremap_try_grow_in_place_locked(
                &as->vm.areas, area, old_address, old_end, rounded_new_len, 0);
            if (grow_st == NEVA_STATUS_OK) {
                vm_address_unlock(&as->vm, irq_state);
                vm_address_unpin(&as->vm);
                return (int64_t)old_address;
            }
            if (grow_st != NEVA_STATUS_ALREADY_EXISTS) {
                vm_address_unlock(&as->vm, irq_state);
                vm_address_unpin(&as->vm);
                return grow_st;
            }
            if ((flags & NEVA_MREMAP_MAYMOVE) == 0) {
                vm_address_unlock(&as->vm, irq_state);
                vm_address_unpin(&as->vm);
                return NEVA_STATUS_NO_MEMORY;
            }
        }

        uintptr_t new_start = 0;
        if ((flags & NEVA_MREMAP_FIXED) != 0) {
            new_start = new_address;
        } else {
            status = vm_mmap_select_range(
                &as->vm.areas, 0, rounded_new_len, 0, &new_start);
            if (status != NEVA_STATUS_OK) {
                vm_address_unlock(&as->vm, irq_state);
                vm_address_unpin(&as->vm);
                return status;
            }
        }

        uintptr_t new_end = new_start + rounded_new_len;
        uintptr_t copy_len = rounded_old_len < rounded_new_len
            ? rounded_old_len : rounded_new_len;
        VmAreaSpec moved = {
            .start = new_start,
            .end = new_end,
            .backing_offset = 0,
            .prot = area->prot,
            .max_prot = area->max_prot,
            .map_flags = area->map_flags
                & ~(VM_MAP_FIXED_NOREPLACE | VM_MAP_FIXED),
            .attributes = area->attributes,
            .kind = VM_AREA_ANONYMOUS,
            .object = NULL,
            .accounting = NULL,
            .owner_id = new_start,
        };
        VmAreaReplace replace = { 0 };
        status = vm_area_replace_prepare(
            &as->vm.areas, &moved, 1, old_address, old_end, &replace);
        if (status != NEVA_STATUS_OK) {
            vm_address_unlock(&as->vm, irq_state);
            vm_address_unpin(&as->vm);
            return status;
        }

        if (thread_cred_snapshot(current).euid != 0U) {
            int64_t final_areas = (int64_t)as->vm.areas.area_count
                + (int64_t)replace.net_area_delta;
            int64_t final_uncommitted = (int64_t)as->vm.areas.uncommitted_count
                + (int64_t)replace.net_uncommitted_delta;
            if ((replace.net_area_delta > 0
                 && (final_areas > (int64_t)VM_UNPRIVILEGED_MAX_AREAS
                     || vm_area_pool_available()
                            <= VM_AREA_POOL_PRIVILEGED_RESERVE))
                || (replace.net_uncommitted_delta > 0
                    && final_uncommitted
                           > (int64_t)VM_UNPRIVILEGED_MAX_UNCOMMITTED_AREAS)) {
                vm_area_replace_cancel(&replace);
                vm_address_unlock(&as->vm, irq_state);
                vm_address_unpin(&as->vm);
                return NEVA_STATUS_QUOTA_EXCEEDED;
            }
        }

        if (((flags & NEVA_MREMAP_FIXED) != 0
             && mmu_prepare_split_range(as, new_start, new_end) < 0)
            || mmu_prepare_split_range(as, old_address, old_end) < 0) {
            vm_area_replace_cancel(&replace);
            vm_address_unlock(&as->vm, irq_state);
            vm_address_unpin(&as->vm);
            return NEVA_STATUS_NO_MEMORY;
        }

        size_t retained_move_count = 0;
        if (vm_retained_has_in_range(&as->vm, old_address,
                                     old_address + copy_len)) {
            for (const VmRetainedPage* page = as->vm.retained_pages;
                 page; page = page->next) {
                if (page->state == VM_PAGE_RETAINED
                    && page->physical_address != 0
                    && page->virtual_address >= old_address
                    && page->virtual_address < old_address + copy_len) {
                    retained_move_count++;
                }
            }
        }
        VmRetainedReservation retained_res = { 0 };
        status = vm_retained_reserve(retained_move_count, &retained_res);
        if (status != NEVA_STATUS_OK) {
            vm_area_replace_cancel(&replace);
            vm_address_unlock(&as->vm, irq_state);
            vm_address_unpin(&as->vm);
            return status;
        }

        uintptr_t prepared_end = new_start;
        for (uintptr_t off = 0; off < copy_len; off += USER_PAGE_SIZE) {
            if (mmu_get_physical(as, old_address + off) == 0) continue;
            uintptr_t dst_va = new_start + off;
            if (mmu_prepare_user_tables(as, dst_va,
                                        dst_va + USER_PAGE_SIZE) < 0) {
                if (prepared_end > new_start) {
                    mmu_prune_empty_user_tables(as, new_start, prepared_end);
                }
                vm_retained_cancel(&retained_res);
                vm_area_replace_cancel(&replace);
                vm_address_unlock(&as->vm, irq_state);
                vm_address_unpin(&as->vm);
                return NEVA_STATUS_NO_MEMORY;
            }
            prepared_end = dst_va + USER_PAGE_SIZE;
        }

        // Non-failing commit phase: unmap overwritten target & shrunk tail,
        // insert new VMA, relocate present/retained private pages, remove src.
        VmDirtyFlushList dirty_flushes = { 0 };
        (void)vm_fault_page_cancel_range(&as->vm, old_address, old_end);
        if ((flags & NEVA_MREMAP_FIXED) != 0) {
            collect_dirty_shared_locked(
                &as->vm.areas, new_start, new_end, &dirty_flushes);
            unmap_vm_range_locked(as, new_start, new_end);
        }
        if (copy_len < rounded_old_len) {
            unmap_vm_range_locked(as, old_address + copy_len, old_end);
        }

        vm_area_replace_commit_insert(&replace);

        for (uintptr_t off = 0; off < copy_len; off += USER_PAGE_SIZE) {
            uintptr_t old_va = old_address + off;
            uintptr_t dst_va = new_start + off;
            uintptr_t paddr = mmu_hide_private_page(as, old_va);
            if (paddr != 0) {
                if ((moved.prot & VM_PROT_EXEC) != 0) {
                    mmu_sync_instruction_page(paddr);
                }
                (void)mmu_restore_private_page(
                    as, dst_va, paddr,
                    mmu_private_page_flags(paddr, moved.prot));
            } else {
                uintptr_t hidden = vm_retained_take(&as->vm, old_va);
                if (hidden != 0) {
                    (void)vm_retained_publish(
                        &as->vm, &retained_res, dst_va, hidden);
                }
            }
        }
        vm_retained_cancel(&retained_res);
        vm_area_replace_commit_finish(&replace);
        mmu_prune_empty_user_tables(as, old_address, old_end);
        if ((flags & NEVA_MREMAP_FIXED) != 0) {
            mmu_prune_empty_user_tables(as, new_start, new_end);
        }

        vm_address_unlock(&as->vm, irq_state);
        vm_address_unpin(&as->vm);
        vm_area_backing_reap_deferred();
        flush_dirty_shared_unlocked(&dirty_flushes);
        return (int64_t)new_start;
    }

    if (area->kind != VM_AREA_VM_OBJECT
        || (area->map_flags & VM_MAP_SHARED) == 0 || area->object == NULL) {
        vm_address_unlock(&as->vm, irq_state);
        vm_address_unpin(&as->vm);
        return NEVA_STATUS_NOT_SUPPORTED;
    }

    VmObject* object = (VmObject*)object_acquire(
        &((VmObject*)area->object)->base);
    vm_address_unlock(&as->vm, irq_state);

    VmDirtyFlushList dirty_flushes = { 0 };
    uint64_t object_irq_state = spinlock_acquire_irqsave(&object->lock);
    irq_state = vm_address_lock(&as->vm);
    area = vm_area_find(&as->vm.areas, old_address);
    if (!area || area->kind != VM_AREA_VM_OBJECT || area->object != object
        || (area->map_flags & VM_MAP_SHARED) == 0
        || (area->attributes & VM_AREA_RESERVED) != 0
        || old_address < area->start || old_end > area->end) {
        status = NEVA_STATUS_INVALID_ARGUMENT;
        goto out_object;
    }

    uint64_t sub_offset = area->backing_offset
        + (uint64_t)(old_address - area->start);
    if (sub_offset > object->size_bytes
        || rounded_new_len > object->size_bytes - sub_offset) {
        status = NEVA_STATUS_INVALID_ARGUMENT;
        goto out_object;
    }

    if ((flags & NEVA_MREMAP_FIXED) == 0 && rounded_new_len > rounded_old_len) {
        NevaStatus grow_st = mremap_try_grow_in_place_locked(
            &as->vm.areas, area, old_address, old_end, rounded_new_len,
            sub_offset);
        if (grow_st == NEVA_STATUS_OK) {
            vm_address_unlock(&as->vm, irq_state);
            spinlock_release(&object->lock);
            spinlock_irq_restore(object_irq_state);
            vm_address_unpin(&as->vm);
            object_release(&object->base);
            return (int64_t)old_address;
        }
        if (grow_st != NEVA_STATUS_ALREADY_EXISTS) {
            status = grow_st;
            goto out_object;
        }
        if ((flags & NEVA_MREMAP_MAYMOVE) == 0) {
            status = NEVA_STATUS_NO_MEMORY;
            goto out_object;
        }
    }

    uintptr_t new_start = 0;
    if ((flags & NEVA_MREMAP_FIXED) != 0) {
        new_start = new_address;
    } else {
        status = vm_mmap_select_range(
            &as->vm.areas, 0, rounded_new_len, 0, &new_start);
        if (status != NEVA_STATUS_OK) goto out_object;
    }

    VmAreaSpec moved = {
        .start = new_start,
        .end = new_start + rounded_new_len,
        .backing_offset = sub_offset,
        .prot = area->prot,
        .max_prot = area->max_prot,
        .map_flags = area->map_flags
            & ~(VM_MAP_FIXED_NOREPLACE | VM_MAP_FIXED),
        .attributes = area->attributes,
        .kind = VM_AREA_VM_OBJECT,
        .object = object,
        .accounting = area->accounting,
        .owner_id = new_start,
    };
    VmAreaReplace replace = { 0 };
    status = vm_area_replace_prepare(
        &as->vm.areas, &moved, 1, old_address, old_end, &replace);
    if (status != NEVA_STATUS_OK) goto out_object;

    if (thread_cred_snapshot(current).euid != 0U) {
        int64_t final_areas = (int64_t)as->vm.areas.area_count
            + (int64_t)replace.net_area_delta;
        int64_t final_uncommitted = (int64_t)as->vm.areas.uncommitted_count
            + (int64_t)replace.net_uncommitted_delta;
        if ((replace.net_area_delta > 0
             && (final_areas > (int64_t)VM_UNPRIVILEGED_MAX_AREAS
                 || vm_area_pool_available()
                        <= VM_AREA_POOL_PRIVILEGED_RESERVE))
            || (replace.net_uncommitted_delta > 0
                && final_uncommitted
                       > (int64_t)VM_UNPRIVILEGED_MAX_UNCOMMITTED_AREAS)) {
            vm_area_replace_cancel(&replace);
            status = NEVA_STATUS_QUOTA_EXCEEDED;
            goto out_object;
        }
    }

    if (((flags & NEVA_MREMAP_FIXED) != 0
         && mmu_prepare_split_range(as, new_start,
                                    new_start + rounded_new_len) < 0)
        || mmu_prepare_split_range(as, old_address, old_end) < 0) {
        vm_area_replace_cancel(&replace);
        status = NEVA_STATUS_NO_MEMORY;
        goto out_object;
    }

    if ((flags & NEVA_MREMAP_FIXED) != 0) {
        collect_dirty_shared_locked(
            &as->vm.areas, new_start, new_start + rounded_new_len,
            &dirty_flushes);
        unmap_vm_range_locked(as, new_start, new_start + rounded_new_len);
    }
    if (rounded_new_len < rounded_old_len) {
        collect_dirty_shared_locked(
            &as->vm.areas, old_address + rounded_new_len, old_end,
            &dirty_flushes);
    }
    unmap_vm_range_locked(as, old_address, old_end);
    vm_area_replace_commit(&replace);
    mmu_prune_empty_user_tables(as, old_address, old_end);
    if ((flags & NEVA_MREMAP_FIXED) != 0) {
        mmu_prune_empty_user_tables(
            as, new_start, new_start + rounded_new_len);
    }

    vm_address_unlock(&as->vm, irq_state);
    spinlock_release(&object->lock);
    spinlock_irq_restore(object_irq_state);
    vm_address_unpin(&as->vm);
    object_release(&object->base);
    vm_area_backing_reap_deferred();
    flush_dirty_shared_unlocked(&dirty_flushes);
    return (int64_t)new_start;

out_object:
    vm_address_unlock(&as->vm, irq_state);
    spinlock_release(&object->lock);
    spinlock_irq_restore(object_irq_state);
    vm_address_unpin(&as->vm);
    object_release(&object->base);
    vm_area_backing_reap_deferred();
    flush_dirty_shared_unlocked(&dirty_flushes);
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
        drain_retained_range_locked(as, new_page_end, old_page_end);
        mmu_unmap_range(as, new_page_end, old_page_end);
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
