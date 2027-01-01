#include "physical_access.h"
#include "arch_cpu.h"
#include "arch_mmu.h"
#include "arch_trap.h"
#include "vm_fault.h"

#include "device_abi.h"
#include "pager_object.h"
#include "pager_dependency.h"
#include "pager_request.h"
#include "pmm.h"
#include "service_runtime.h"
#include "thread.h"
#include "vm.h"
#include "vm_failure.h"
#include "vm_object.h"
#include "audit_metrics.h"
#ifndef NEVA_HOST_TEST
#include "cpulocal.h"
#include "timekeeping.h"
extern int pager_binding_is_live(PagerObject* pager);
extern void pager_object_retire_binding(PagerObject* pager,
                                        NevaThread* server);
#endif

#define VM_FAULT_AROUND_PAGES 16U
#define VM_USER_PAGER_TIMEOUT_MS 2000ULL

extern void* kmalloc(size_t size);
extern void kfree(void* pointer);

static uintptr_t page_floor(uintptr_t address) {
    return address & ~((uintptr_t)USER_PAGE_SIZE - 1);
}

static void zero_page(uintptr_t physical) {
    uint64_t* words = physical_to_kernel(physical);
    for (size_t i = 0; i < USER_PAGE_SIZE / sizeof(uint64_t); i++) {
        words[i] = 0;
    }
}

static void copy_page(uintptr_t destination, uintptr_t source) {
    const uint64_t* source_words = physical_to_kernel(source);
    uint64_t* destination_words = physical_to_kernel(destination);
    for (size_t i = 0; i < USER_PAGE_SIZE / sizeof(uint64_t); i++) {
        destination_words[i] = source_words[i];
    }
}

static int area_allows(const VmArea* area, VmAccessType access) {
    if (!area || area->kind == VM_AREA_GUARD || area->prot == VM_PROT_NONE) {
        return 0;
    }
    if (access == VM_ACCESS_WRITE) {
        return (area->prot & VM_PROT_WRITE) != 0;
    }
    if (access == VM_ACCESS_EXECUTE) {
        return (area->prot & VM_PROT_EXEC) != 0;
    }
    return (area->prot & VM_PROT_READ) != 0;
}

static int page_already_satisfies_access(AddressSpace* as,
                                         uintptr_t virtual_page,
                                         VmAccessType access) {
    if (access == VM_ACCESS_EXECUTE) {
        return mmu_user_executable(as, virtual_page) != 0;
    }
    uintptr_t translated = 0;
    return mmu_translate_user(
        as, virtual_page, access == VM_ACCESS_WRITE, &translated) == 0;
}

static int area_is_lazy_private(const VmArea* area) {
    return area && (area->map_flags & VM_MAP_PRIVATE) != 0
        && (area->max_prot & VM_PROT_WRITE) != 0
        && (area->kind == VM_AREA_ANONYMOUS
            || area->kind == VM_AREA_IMAGE
            || area->kind == VM_AREA_HEAP
            || area->kind == VM_AREA_STACK);
}

static uint64_t pte_flags_for_area(const VmArea* area) {
    if ((area->prot & VM_PROT_EXEC) != 0) return PTE_USER_PRIVATE_RX;
    return (area->prot & VM_PROT_WRITE) != 0
        ? PTE_USER_PRIVATE_RW : PTE_USER_PRIVATE_RO;
}

static PagerAccess pager_access_from_vm(VmAccessType access) {
    if (access == VM_ACCESS_WRITE) return PAGER_ACCESS_WRITE;
    if (access == VM_ACCESS_EXECUTE) return PAGER_ACCESS_EXECUTE;
    return PAGER_ACCESS_READ;
}

static uint64_t pager_cached_pte_flags(const VmArea* area) {
    if (area && (area->prot & VM_PROT_EXEC) != 0) {
        return PTE_USER_VM_OBJECT_RX;
    }
    if (area && area->object
        && (((const VmObject*)area->object)->flags
            & VM_OBJECT_FLAG_ANONYMOUS) != 0
        && (area->map_flags & VM_MAP_SHARED) != 0
        && (area->prot & VM_PROT_WRITE) != 0) {
        return PTE_USER_VM_OBJECT_RW;
    }
    return PTE_USER_VM_OBJECT_RO;
}

static int pager_area_matches(const VmArea* area, uintptr_t virtual_page,
                              VmAreaBacking* backing, VmObject* object,
                              uint64_t page_index, VmAccessType access) {
    if (!area || area->kind != VM_AREA_VM_OBJECT
        || area->accounting != backing || area->object != object
        || !area_allows(area, access) || virtual_page < area->start
        || virtual_page >= area->end) {
        return 0;
    }
    uint64_t delta = virtual_page - area->start;
    return delta <= UINT64_MAX - area->backing_offset
        && (area->backing_offset + delta) / USER_PAGE_SIZE == page_index;
}

static NevaStatus pager_retry_if_mapping_current(
        AddressSpace* as, uintptr_t address, uintptr_t virtual_page,
        VmAreaBacking* backing, VmObject* object, uint64_t page_index,
        VmAccessType access, NevaStatus terminal_status) {
    uint64_t irq_state = vm_address_lock(&as->vm);
    const VmArea* area = vm_area_find(&as->vm.areas, address);
    int current = pager_area_matches(
        area, virtual_page, backing, object, page_index, access)
        && vm_retained_find(&as->vm, virtual_page) == 0;
    int satisfied = current
        && page_already_satisfies_access(as, virtual_page, access);
    vm_address_unlock(&as->vm, irq_state);
    if (!current) return terminal_status;
    // A matching request can be PREPARING on another CPU, or can complete
    // between snapshot acquisition and waiter attachment. Yield without
    // holding VM/pager locks; the retry either joins the ACTIVE request, maps
    // its resident page, or observes an authoritative mapping change.
    return satisfied ? NEVA_STATUS_OK : NEVA_STATUS_WOULD_BLOCK;
}

typedef struct {
    VmObject* object;
    uint64_t page_index;
    uint64_t dirty_generation;
} PagerDirtyDelivery;

static void pager_dirty_delivery_complete(void* opaque, NevaStatus status,
                                          NevaThread* server) {
    (void)server;
    PagerDirtyDelivery* delivery = (PagerDirtyDelivery*)opaque;
    if (!delivery) return;
    if (status != NEVA_STATUS_OK) {
        uint64_t irq_state = spinlock_acquire_irqsave(
            &delivery->object->lock);
        VmObjectResidentPage* page = vm_object_resident_find_locked(
            delivery->object, 0, delivery->page_index);
        if (page && (page->dirty_generation == delivery->dirty_generation
                     || page->pending_dirty_generation
                            == delivery->dirty_generation)) {
            page->dirty_error = status;
        }
        spinlock_release(&delivery->object->lock);
        spinlock_irq_restore(irq_state);
    }
    object_release(&delivery->object->base);
    kfree(delivery);
}

static NevaStatus pager_mark_shared_dirty(
        NevaThread* thread, AddressSpace* as, uintptr_t virtual_page,
        VmAreaBacking* backing, VmObject* object, uint64_t page_index,
        uintptr_t mapped_physical) {
    if (!as || !backing || !object || !object->pager
        || mapped_physical == 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (thread && thread->address_space == as
        && object->pager->service_domain
               == (NevaObject*)thread->service_domain) {
        return NEVA_STATUS_BAD_STATE;
    }

    // Fast peek: avoid kmalloc/kfree when the page is already marked dirty.
    uint64_t object_irq_state = spinlock_acquire_irqsave(&object->lock);
    VmObjectResidentPage* resident = vm_object_resident_find_locked(
        object, object->generation, page_index);
    if (resident && resident->physical_address != mapped_physical) {
        resident = NULL;
    }
    int already_dirty = (resident != NULL && object->generation != 0
                         && page_index < object->size_bytes / USER_PAGE_SIZE
                         && resident->dirty_generation != 0);
    spinlock_release(&object->lock);
    spinlock_irq_restore(object_irq_state);

    PagerDirtyDelivery* delivery = NULL;
    if (!already_dirty) {
        delivery = (PagerDirtyDelivery*)kmalloc(sizeof(*delivery));
        if (!delivery) return NEVA_STATUS_NO_MEMORY;
    }

    object_irq_state = spinlock_acquire_irqsave(&object->lock);
    resident = vm_object_resident_find_locked(
        object, object->generation, page_index);
    if (resident && resident->physical_address != mapped_physical) {
        resident = NULL;
    }
    int delivery_prepared = 0;
    int delivery_queued = 0;
    uint64_t prepared_generation = 0;
    NevaStatus status = NEVA_STATUS_OK;
    if (!resident || object->generation == 0
        || page_index >= object->size_bytes / USER_PAGE_SIZE) {
        status = NEVA_STATUS_STALE;
    } else if (resident->dirty_generation == 0
               && resident->pending_dirty_generation != 0) {
        status = NEVA_STATUS_WOULD_BLOCK;
    } else if (resident->dirty_generation == 0) {
        if (!delivery) {
            spinlock_release(&object->lock);
            spinlock_irq_restore(object_irq_state);
            delivery = (PagerDirtyDelivery*)kmalloc(sizeof(*delivery));
            if (!delivery) return NEVA_STATUS_NO_MEMORY;
            object_irq_state = spinlock_acquire_irqsave(&object->lock);
            resident = vm_object_resident_find_locked(
                object, object->generation, page_index);
            if (resident && resident->physical_address != mapped_physical) {
                resident = NULL;
            }
            if (!resident || object->generation == 0
                || page_index >= object->size_bytes / USER_PAGE_SIZE) {
                status = NEVA_STATUS_STALE;
            } else if (resident->dirty_generation == 0
                       && resident->pending_dirty_generation != 0) {
                status = NEVA_STATUS_WOULD_BLOCK;
            }
        }
        if (status == NEVA_STATUS_OK && resident->dirty_generation == 0) {
            if (object->next_dirty_generation == 0
                || object->dirty_pages == UINT64_MAX) {
                status = NEVA_STATUS_LIMIT_REACHED;
            } else {
                uint64_t dirty_generation = object->next_dirty_generation;
                *delivery = (PagerDirtyDelivery){
                    .object = (VmObject*)object_acquire(&object->base),
                    .page_index = page_index,
                    .dirty_generation = dirty_generation,
                };
                resident->pending_dirty_generation = dirty_generation;
                resident->dirty_error = NEVA_STATUS_OK;
                object->next_dirty_generation++;
                prepared_generation = dirty_generation;
                delivery_prepared = 1;
            }
        }
    }
    spinlock_release(&object->lock);
    spinlock_irq_restore(object_irq_state);
    if (status != NEVA_STATUS_OK) {
        if (delivery) kfree(delivery);
        return status;
    }
    if (delivery_prepared) {
        NevaPagerFaultV1 notification = {
            .magic = NEVA_PAGER_FAULT_MAGIC,
            .version = NEVA_PAGER_ABI_VERSION,
            .size = sizeof(notification),
            .request = PAGER_REQUEST_DIRTY,
            .access = PAGER_ACCESS_WRITE,
            .fault_cookie = prepared_generation,
            .pager_id = object->pager_id,
            .pager_generation = object->pager_generation,
            .object_id = object->object_id,
            .object_generation = object->generation,
            .page_index = page_index,
        };
        status = service_port_enqueue_pager_fault(
            object->pager->service_port,
            object->pager->service_port_generation,
            &notification, NULL, pager_dirty_delivery_complete, delivery);
        delivery_queued = status == NEVA_STATUS_OK;
        object_irq_state = spinlock_acquire_irqsave(&object->lock);
        resident = vm_object_resident_find_locked(object, 0, page_index);
        if (resident
            && (resident->physical_address != mapped_physical
                || resident->pending_dirty_generation
                       != prepared_generation)) {
            resident = NULL;
        }
        if (!resident) {
            status = NEVA_STATUS_STALE;
        } else if (status == NEVA_STATUS_OK) {
            resident->dirty_generation = prepared_generation;
            resident->pending_dirty_generation = 0;
            if (resident->writeback_generation == 0) {
                object->dirty_pages++;
            }
        } else {
            resident->pending_dirty_generation = 0;
        }
        spinlock_release(&object->lock);
        spinlock_irq_restore(object_irq_state);
        if (status != NEVA_STATUS_OK && !delivery_queued) {
            object_release(&delivery->object->base);
            kfree(delivery);
        }
#ifndef NEVA_HOST_TEST
        if (status == NEVA_STATUS_PEER_CLOSED
            || status == NEVA_STATUS_STALE) {
            pager_object_retire_binding(object->pager, NULL);
        }
#endif
        if (status != NEVA_STATUS_OK) return status;
    } else {
        if (delivery) kfree(delivery);
    }

    object_irq_state = spinlock_acquire_irqsave(&object->lock);
    uint64_t vm_irq_state = vm_address_lock(&as->vm);
    resident = vm_object_resident_find_locked(
        object, object->generation, page_index);
    const VmArea* area = vm_area_find(&as->vm.areas, virtual_page);
    int still_valid = !object->revoked
        && (object->seals & VM_OBJECT_SEAL_WRITE) == 0
        && resident != NULL
        && resident->physical_address == mapped_physical
        && resident->dirty_generation != 0
        && pager_area_matches(
            area, virtual_page, backing, object, page_index, VM_ACCESS_WRITE)
        && (area->map_flags & VM_MAP_SHARED) != 0
        && mmu_get_physical(as, virtual_page) == mapped_physical;
    if (resident && resident->physical_address == mapped_physical
        && resident->writeback_generation != 0) {
        status = NEVA_STATUS_WOULD_BLOCK;
    } else if (!still_valid) {
        status = NEVA_STATUS_STALE;
    } else if (mmu_remap_page(
                   as, virtual_page, PTE_USER_VM_OBJECT_RW) < 0) {
        status = NEVA_STATUS_BAD_STATE;
    }
    vm_address_unlock(&as->vm, vm_irq_state);
    spinlock_release(&object->lock);
    spinlock_irq_restore(object_irq_state);
    return status;
}

static NevaStatus vm_object_promote_private_cow(
        AddressSpace* as, uintptr_t address, uintptr_t virtual_page,
        VmAreaBacking* backing, VmObject* object, uint64_t page_index,
        uintptr_t source_physical) {
    if (!as || !backing || !object || source_physical == 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (pmm_frame_acquire(source_physical) != 0) {
        return NEVA_STATUS_STALE;
    }
    uintptr_t replacement = vm_failure_test_should_fail(VM_FAILURE_DATA_PAGE)
        ? 0 : pmm_alloc_committed_page();
    if (replacement == 0) {
        (void)pmm_frame_release(source_physical);
        return NEVA_STATUS_NO_MEMORY;
    }
    copy_page(replacement, source_physical);
    (void)pmm_frame_release(source_physical);

    uint64_t vm_irq_state = vm_address_lock(&as->vm);
    const VmArea* area = vm_area_find(&as->vm.areas, address);
    NevaStatus status = NEVA_STATUS_STALE;
    if (pager_area_matches(area, virtual_page, backing, object, page_index,
                           VM_ACCESS_WRITE)
        && (area->map_flags & VM_MAP_PRIVATE) != 0
        && (as->vm.retained_count == 0U
            || vm_retained_find(&as->vm, virtual_page) == 0)) {
        uint64_t priv_flags = pte_flags_for_area(area);
#if !defined(NEVA_HOST_TEST) && (MMU_VA_BITS == 48)
        uint64_t* pte = mmu_walk_user_pte(as, virtual_page, 1);
        if (!pte) {
            mmu_prune_empty_user_tables(
                as, virtual_page, virtual_page + USER_PAGE_SIZE);
            status = NEVA_STATUS_NO_MEMORY;
        } else {
            uint64_t cur_entry = *pte;
            uintptr_t current_phys = (cur_entry & PTE_VALID)
                ? (cur_entry & ((1ULL << 48) - 1) & ~((1ULL << 12) - 1)) : 0;
            if (current_phys == source_physical) {
                if (mmu_promote_vm_object_cow_pte(
                        as, area, virtual_page, pte, source_physical,
                        replacement, priv_flags) == 0) {
                    replacement = 0;
                    status = NEVA_STATUS_OK;
                }
            } else if (current_phys == 0) {
                if (mmu_map_page_area_pte(as, area, virtual_page, pte,
                                          replacement, priv_flags) == 0) {
                    replacement = 0;
                    status = NEVA_STATUS_OK;
                } else {
                    mmu_prune_empty_user_tables(
                        as, virtual_page, virtual_page + USER_PAGE_SIZE);
                    status = NEVA_STATUS_NO_MEMORY;
                }
            } else if ((cur_entry & PTE_USER) != 0
                       && (cur_entry & PTE_RO) == 0) {
                status = NEVA_STATUS_OK;
            }
        }
#else
        uintptr_t current_phys = mmu_get_physical(as, virtual_page);
        if (current_phys == source_physical) {
            if (mmu_promote_vm_object_cow(
                    as, virtual_page, source_physical, replacement,
                    priv_flags) == 0) {
                replacement = 0;
                status = NEVA_STATUS_OK;
            }
        } else if (current_phys == 0) {
            if (mmu_prepare_user_tables(
                    as, virtual_page, virtual_page + USER_PAGE_SIZE) == 0
                && mmu_map_page(as, virtual_page, replacement,
                                priv_flags) == 0) {
                replacement = 0;
                status = NEVA_STATUS_OK;
            } else {
                mmu_prune_empty_user_tables(
                    as, virtual_page, virtual_page + USER_PAGE_SIZE);
                status = NEVA_STATUS_NO_MEMORY;
            }
        } else if (page_already_satisfies_access(
                       as, virtual_page, VM_ACCESS_WRITE)) {
            status = NEVA_STATUS_OK;
        }
#endif
    }
    vm_address_unlock(&as->vm, vm_irq_state);
    if (replacement != 0) pmm_free_page(replacement);
    if (status == NEVA_STATUS_OK) {
        audit_metric_add(AUDIT_METRIC_COW_FAULT, 1);
    }
    return status;
}

static NevaStatus vm_fault_admit_pager_pinned_locked(
        NevaThread* thread, AddressSpace* as, uintptr_t address,
        VmAccessType access, const VmArea* area, uint64_t irq_state,
        int* blocked_out) {
    NevaStatus status = NEVA_STATUS_OK;
    uintptr_t virtual_page = page_floor(address);
    VmAreaBacking* backing = NULL;
    VmObject* object = NULL;
    uint64_t page_index = 0;
    int dependency_admitted = 0;
    uintptr_t mapped_physical = 0;

    if (!area || area->kind != VM_AREA_VM_OBJECT) {
        status = NEVA_STATUS_NOT_FOUND;
        goto unlock;
    }
    if (!area_allows(area, access)) {
        status = NEVA_STATUS_ACCESS_DENIED;
        goto unlock;
    }
    int is_private_vmo_write = 0;
    mapped_physical = mmu_get_physical(as, virtual_page);
    if (mapped_physical != 0) {
        if (page_already_satisfies_access(as, virtual_page, access)) {
            // A peer thread already mapped this page with sufficient rights.
            status = NEVA_STATUS_OK;
            goto unlock;
        }
        if (access != VM_ACCESS_WRITE) {
            status = NEVA_STATUS_BAD_STATE;
            goto unlock;
        }
        if ((area->map_flags & VM_MAP_PRIVATE) != 0) {
            uintptr_t cow_source = 0;
            if (mmu_get_cow_page(as, virtual_page, &cow_source) == 0) {
                // Already promoted to a forked private COW page; delegate to vm_fault_resolve.
                status = NEVA_STATUS_NOT_FOUND;
                goto unlock;
            }
            is_private_vmo_write = 1;
        } else if ((area->map_flags & VM_MAP_SHARED) == 0) {
            status = NEVA_STATUS_BAD_STATE;
            goto unlock;
        }
    }
    if (as->vm.retained_count != 0U
        && vm_retained_find(&as->vm, virtual_page) != 0) {
        status = NEVA_STATUS_BAD_STATE;
        goto unlock;
    }
    backing = (VmAreaBacking*)area->accounting;
    status = vm_area_backing_acquire(backing);
    if (status != NEVA_STATUS_OK) goto unlock;
    object = (VmObject*)area->object;
    if (__atomic_load_n(&object->revoked, __ATOMIC_ACQUIRE)) {
        status = NEVA_STATUS_STALE;
        goto unlock;
    }
    uint64_t delta = virtual_page - area->start;
    if (delta > UINT64_MAX - area->backing_offset) {
        status = NEVA_STATUS_OVERFLOW;
        goto unlock;
    }
    page_index = (area->backing_offset + delta) / USER_PAGE_SIZE;
    int map_private_write = (access == VM_ACCESS_WRITE
                             && (area->map_flags & VM_MAP_PRIVATE) != 0);

unlock:
    vm_address_unlock(&as->vm, irq_state);
    if (status != NEVA_STATUS_OK) goto out;

    if (mapped_physical != 0) {
        if (is_private_vmo_write) {
            status = vm_object_promote_private_cow(
                as, address, virtual_page, backing, object, page_index,
                mapped_physical);
        } else {
            status = pager_mark_shared_dirty(
                thread, as, virtual_page, backing, object, page_index,
                mapped_physical);
        }
        goto out;
    }

    uintptr_t cached_physical = 0;
    uint64_t cached_generation = 0;
    status = vm_object_resident_acquire(
        object, page_index, &cached_physical, &cached_generation);
    if (status == NEVA_STATUS_OK) {
        if (map_private_write) {
            status = vm_object_promote_private_cow(
                as, address, virtual_page, backing, object, page_index,
                cached_physical);
            (void)pmm_frame_release(cached_physical);
            if (status == NEVA_STATUS_OK) {
                if (object->pager) pager_object_record_cache_hit(object->pager);
                audit_metric_add(AUDIT_METRIC_PAGER_FAULT, 1);
            }
            goto out;
        }
        uint64_t object_irq_state = spinlock_acquire_irqsave(&object->lock);
        irq_state = vm_address_lock(&as->vm);
        area = vm_area_find(&as->vm.areas, address);
        int still_valid = pager_area_matches(
            area, virtual_page, backing, object, page_index, access)
            && object->generation == cached_generation
            && page_index < object->size_bytes / USER_PAGE_SIZE
            && mmu_get_physical(as, virtual_page) == 0
            && (as->vm.retained_count == 0U
                || vm_retained_find(&as->vm, virtual_page) == 0);
        if (!still_valid) {
            if (pager_area_matches(area, virtual_page, backing, object,
                                   page_index, access)
                && (as->vm.retained_count == 0U
                    || vm_retained_find(&as->vm, virtual_page) == 0)) {
                status = page_already_satisfies_access(as, virtual_page, access)
                    ? NEVA_STATUS_OK : NEVA_STATUS_WOULD_BLOCK;
            } else {
                status = NEVA_STATUS_STALE;
            }
        } else {
            uint64_t pte_flags = pager_cached_pte_flags(area);
            if (pte_flags == PTE_USER_VM_OBJECT_RX) {
                VmObjectResidentPage* primary = vm_object_resident_find_locked(
                    object, cached_generation, page_index);
                if (primary && !primary->icache_synced) {
                    mmu_sync_instruction_page(cached_physical);
                    primary->icache_synced = 1;
                }
            }
            if (mmu_prepare_user_tables(
                    as, virtual_page,
                    virtual_page + USER_PAGE_SIZE) < 0
                || mmu_map_page(
                       as, virtual_page, cached_physical, pte_flags) < 0) {
                mmu_prune_empty_user_tables(
                    as, virtual_page, virtual_page + USER_PAGE_SIZE);
                status = NEVA_STATUS_NO_MEMORY;
            } else if ((area->prot & VM_PROT_WRITE) == 0
                       || ((area->map_flags & VM_MAP_SHARED) != 0
                           && (object->flags & VM_OBJECT_FLAG_ANONYMOUS) != 0
                           && object->pager == NULL)) {
                uint64_t object_pages = object->size_bytes / USER_PAGE_SIZE;
                uintptr_t pmd_end =
                    ((virtual_page >> MMU_PMD_SHIFT) + 1ULL) << MMU_PMD_SHIFT;
                int has_retained = as->vm.retained_count != 0U;
                int need_icache_sync = (pte_flags == PTE_USER_VM_OBJECT_RX);
                for (uint64_t step = 1U; step < VM_FAULT_AROUND_PAGES; step++) {
                    uint64_t next_page = page_index + step;
                    uintptr_t next_va = virtual_page
                        + (uintptr_t)(step * USER_PAGE_SIZE);
                    if (next_page >= object_pages || next_va >= area->end
                        || next_va < virtual_page) {
                        break;
                    }
                    VmObjectResidentPage* neighbor =
                        vm_object_resident_find_locked(
                            object, cached_generation, next_page);
                    if (!neighbor) break;
                    if (mmu_get_physical(as, next_va) != 0
                        || (has_retained
                            && vm_retained_find(&as->vm, next_va) != 0)) {
                        continue;
                    }
                    if (next_va >= pmd_end) {
                        if (mmu_prepare_user_tables(
                                as, next_va, next_va + USER_PAGE_SIZE) < 0) {
                            mmu_prune_empty_user_tables(
                                as, next_va, next_va + USER_PAGE_SIZE);
                            break;
                        }
                        pmd_end =
                            ((next_va >> MMU_PMD_SHIFT) + 1ULL)
                            << MMU_PMD_SHIFT;
                    }
                    if (need_icache_sync && !neighbor->icache_synced) {
                        mmu_sync_instruction_page(neighbor->physical_address);
                        neighbor->icache_synced = 1;
                    }
                    if (mmu_map_page(
                            as, next_va, neighbor->physical_address,
                            pte_flags) < 0) {
                        mmu_prune_empty_user_tables(
                            as, next_va, next_va + USER_PAGE_SIZE);
                        break;
                    }
                }
            }
        }
        vm_address_unlock(&as->vm, irq_state);
        spinlock_release(&object->lock);
        spinlock_irq_restore(object_irq_state);
        (void)pmm_frame_release(cached_physical);
        if (status == NEVA_STATUS_OK) {
            if (object->pager) pager_object_record_cache_hit(object->pager);
            audit_metric_add(AUDIT_METRIC_PAGER_FAULT, 1);
        }
        goto out;
    }
    if (status != NEVA_STATUS_NOT_FOUND) goto out;

    if ((object->flags & VM_OBJECT_FLAG_DEVICE_APERTURE) != 0) {
        uint64_t object_irq_state = spinlock_acquire_irqsave(&object->lock);
        irq_state = vm_address_lock(&as->vm);
        area = vm_area_find(&as->vm.areas, address);
        if (!pager_area_matches(area, virtual_page, backing, object,
                                page_index, access)
            || page_index >= object->size_bytes / USER_PAGE_SIZE) {
            status = NEVA_STATUS_STALE;
        } else {
            uint64_t attr = (object->device_mmio_flags
                             & NEVA_MMIO_FLAG_PREFETCHABLE) != 0
                ? PTE_ATTR_NORMAL_NC : PTE_ATTR_DEVICE;
            uint64_t pte_flags = PTE_VALID | PTE_AF | PTE_NG | PTE_USER
                | PTE_INNER_SH | attr | PTE_PXN | PTE_UXN | PTE_BACKING_DEVICE;
            if ((area->prot & VM_PROT_WRITE) == 0) {
                pte_flags |= PTE_RO;
            }
            uint64_t object_pages = object->size_bytes / USER_PAGE_SIZE;
            int has_retained = as->vm.retained_count != 0U;
            status = NEVA_STATUS_OK;
            int mapped_block_2m = 0;
#if !defined(NEVA_HOST_TEST) && (MMU_VA_BITS == 48)
            uintptr_t block_size = (uintptr_t)1ULL << MMU_PMD_SHIFT;
            uintptr_t block_va = virtual_page & ~(block_size - 1U);
            if (block_va >= area->start
                && area->end - block_va >= block_size
                && !vm_retained_has_in_range(&as->vm, block_va,
                                             block_va + block_size)) {
                uint64_t block_off = area->backing_offset
                    + (uint64_t)(block_va - area->start);
                if (block_off <= object->size_bytes
                    && object->size_bytes - block_off >= block_size) {
                    uintptr_t block_pa = object->device_physical_base
                        + (uintptr_t)block_off;
                    if ((block_pa & (block_size - 1U)) == 0
                        && mmu_map_user_block_2m(as, block_va, block_pa,
                                                 pte_flags) == 0) {
                        mapped_block_2m = 1;
                    }
                }
            }
#endif
            for (uint64_t step = 0U;
                 !mapped_block_2m && step < VM_FAULT_AROUND_PAGES; step++) {
                uint64_t cur_page = page_index + step;
                uintptr_t cur_va = virtual_page
                    + (uintptr_t)(step * USER_PAGE_SIZE);
                if (cur_page >= object_pages || cur_va >= area->end
                    || cur_va < virtual_page) {
                    break;
                }
                if (mmu_get_physical(as, cur_va) != 0
                    || (has_retained && vm_retained_find(&as->vm, cur_va) != 0)) {
                    continue;
                }
                uintptr_t cur_pa = object->device_physical_base
                    + (uintptr_t)(cur_page * USER_PAGE_SIZE);
                if (mmu_prepare_user_tables(as, cur_va, cur_va + USER_PAGE_SIZE) < 0
                    || mmu_map_page(as, cur_va, cur_pa, pte_flags) < 0) {
                    mmu_prune_empty_user_tables(
                        as, cur_va, cur_va + USER_PAGE_SIZE);
                    if (step == 0U) status = NEVA_STATUS_NO_MEMORY;
                    break;
                }
            }
            if (status == NEVA_STATUS_OK) {
                arch_mmu_publish_pte();
            }
        }
        vm_address_unlock(&as->vm, irq_state);
        spinlock_release(&object->lock);
        spinlock_irq_restore(object_irq_state);
        goto out;
    }

    if ((object->flags & VM_OBJECT_FLAG_ANONYMOUS) != 0) {
        status = vm_object_anonymous_resident_get_or_alloc(
            object, page_index, &cached_physical, &cached_generation);
        if (status == NEVA_STATUS_OK) {
            if (map_private_write) {
                status = vm_object_promote_private_cow(
                    as, address, virtual_page, backing, object, page_index,
                    cached_physical);
                (void)pmm_frame_release(cached_physical);
                if (status == NEVA_STATUS_OK) {
                    audit_metric_add(AUDIT_METRIC_MINOR_FAULT, 1);
                }
                goto out;
            }
            uint64_t object_irq_state = spinlock_acquire_irqsave(&object->lock);
            irq_state = vm_address_lock(&as->vm);
            area = vm_area_find(&as->vm.areas, address);
            int still_valid = pager_area_matches(
                area, virtual_page, backing, object, page_index, access)
                && object->generation == cached_generation
                && page_index < object->size_bytes / USER_PAGE_SIZE
                && mmu_get_physical(as, virtual_page) == 0
                && vm_retained_find(&as->vm, virtual_page) == 0;
            if (!still_valid) {
                if (pager_area_matches(area, virtual_page, backing, object,
                                       page_index, access)
                    && vm_retained_find(&as->vm, virtual_page) == 0) {
                    status = page_already_satisfies_access(
                                 as, virtual_page, access)
                        ? NEVA_STATUS_OK : NEVA_STATUS_WOULD_BLOCK;
                } else {
                    status = NEVA_STATUS_STALE;
                }
            } else if (mmu_prepare_user_tables(
                           as, virtual_page,
                           virtual_page + USER_PAGE_SIZE) < 0
                       || mmu_map_page(
                              as, virtual_page, cached_physical,
                              pager_cached_pte_flags(area)) < 0) {
                mmu_prune_empty_user_tables(
                    as, virtual_page, virtual_page + USER_PAGE_SIZE);
                status = NEVA_STATUS_NO_MEMORY;
            }
            vm_address_unlock(&as->vm, irq_state);
            spinlock_release(&object->lock);
            spinlock_irq_restore(object_irq_state);
            (void)pmm_frame_release(cached_physical);
            if (status == NEVA_STATUS_OK) {
                audit_metric_add(AUDIT_METRIC_MINOR_FAULT, 1);
            }
        }
        goto out;
    }

    PagerObject* pager = object->pager;
    pager_object_record_cache_miss(pager);
    if (!pager || pager->service_domain == (NevaObject*)thread->service_domain) {
        if (pager) {
            uint64_t pager_irq_state = spinlock_acquire_irqsave(&pager->lock);
            if (pager->recursion_rejects != UINT64_MAX) {
                pager->recursion_rejects++;
            }
            spinlock_release(&pager->lock);
            spinlock_irq_restore(pager_irq_state);
        }
        status = NEVA_STATUS_BAD_STATE;
        goto out;
    }

    if (thread->service_pager_id != 0) {
        status = pager_dependency_admit(
            thread, thread->service_pager_id, pager->pager_id);
        if (status == NEVA_STATUS_BAD_STATE) {
            uint64_t pager_irq_state = spinlock_acquire_irqsave(&pager->lock);
            if (pager->recursion_rejects != UINT64_MAX) {
                pager->recursion_rejects++;
            }
            spinlock_release(&pager->lock);
            spinlock_irq_restore(pager_irq_state);
        }
        if (status != NEVA_STATUS_OK) goto out;
        dependency_admitted = 1;
    }

    // NV-H11: Cold write fault on a VM_MAP_PRIVATE mapping of a read-only
    // pager VMO only needs read access from the pager; the subsequent retry
    // promotes the clean resident page into a private COW frame.
    PagerAccess pager_access = map_private_write
        ? PAGER_ACCESS_READ : pager_access_from_vm(access);
    PagerRequestSnapshot snapshot = { 0 };
    status = pager_request_begin(
        pager, object, page_index, pager_access, &snapshot);
    if (status == NEVA_STATUS_BUSY || status == NEVA_STATUS_ALREADY_EXISTS) {
        status = pager_retry_if_mapping_current(
            as, address, virtual_page, backing, object, page_index,
            access, status);
        goto out;
    }
    if (status != NEVA_STATUS_OK) goto out;

    irq_state = vm_address_lock(&as->vm);
    area = vm_area_find(&as->vm.areas, address);
    int still_valid = pager_area_matches(
        area, virtual_page, backing, object, page_index, access)
        && mmu_get_physical(as, virtual_page) == 0
        && vm_retained_find(&as->vm, virtual_page) == 0;
    vm_address_unlock(&as->vm, irq_state);
    if (!still_valid) {
        if (snapshot.created) {
            (void)pager_request_complete_failure(
                snapshot.pager, snapshot.cookie,
                NEVA_STATUS_CANCELLED, NULL);
        }
        pager_request_snapshot_release(&snapshot);
        status = pager_retry_if_mapping_current(
            as, address, virtual_page, backing, object, page_index,
            access, NEVA_STATUS_STALE);
        goto out;
    }

    status = pager_request_admit_blocked(
        &snapshot, thread, as, virtual_page, pager_access, blocked_out);
    if (status == NEVA_STATUS_STALE) {
        status = pager_retry_if_mapping_current(
            as, address, virtual_page, backing, object, page_index,
            access, status);
    }
    if (status == NEVA_STATUS_OK) {
        audit_metric_add(AUDIT_METRIC_PAGER_FAULT, 1);
    }

out:
    if (dependency_admitted && !*blocked_out) {
        pager_dependency_release(thread);
    }
    vm_area_backing_release(backing);
    vm_address_unpin(&as->vm);
    vm_area_backing_reap_deferred();
    return status;
}

NevaStatus vm_fault_admit_pager(NevaThread* thread, uintptr_t address,
                                VmAccessType access, int* blocked_out) {
    if (!thread || !thread->address_space || !blocked_out || *blocked_out
        || (access != VM_ACCESS_READ && access != VM_ACCESS_WRITE
            && access != VM_ACCESS_EXECUTE)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }

    AddressSpace* as = thread->address_space;
    NevaStatus status = vm_address_pin(&as->vm);
    if (status != NEVA_STATUS_OK) return status;

    uint64_t irq_state = vm_address_lock(&as->vm);
    const VmArea* area = vm_area_find(&as->vm.areas, address);
    return vm_fault_admit_pager_pinned_locked(
        thread, as, address, access, area, irq_state, blocked_out);
}

static VmFaultResult vm_fault_resolve_pinned_locked(
        AddressSpace* as, uintptr_t address, VmAccessType access,
        const VmArea* area, uint64_t irq_state) {
    uintptr_t virtual_page = page_floor(address);
    uint64_t claim_id = 0;
    if (!area_allows(area, access)) {
        vm_address_unlock(&as->vm, irq_state);
        vm_address_unpin(&as->vm);
        return VM_FAULT_INVALID;
    }

#if !defined(NEVA_HOST_TEST) && (MMU_VA_BITS == 48)
    // NV-C08 single-walk fast path: one PT walk + direct leaf inspection.
    uint64_t* pte = mmu_walk_user_pte(as, virtual_page, 0);
    uint64_t entry = pte ? *pte : 0ULL;

    if ((entry & PTE_VALID) != 0) {
        if ((entry & PTE_USER) != 0) {
            int satisfied = (access == VM_ACCESS_EXECUTE)
                ? ((entry & PTE_UXN) == 0)
                : (access == VM_ACCESS_WRITE ? ((entry & PTE_RO) == 0) : 1);
            if (satisfied
                && (as->vm.retained_count == 0U
                    || vm_retained_find(&as->vm, virtual_page) == 0)) {
                vm_address_unlock(&as->vm, irq_state);
                vm_address_unpin(&as->vm);
                return VM_FAULT_RESOLVED;
            }
            if (access == VM_ACCESS_WRITE
                && (entry & PTE_BACKING_MASK) == PTE_BACKING_PRIVATE
                && (entry & PTE_SW_COW) != 0 && (entry & PTE_RO) != 0) {
                uintptr_t cow_source = entry & ((1ULL << 48) - 1)
                    & ~((1ULL << 12) - 1);
                if (pmm_frame_refcount(cow_source) == 1) {
                    int resolved = mmu_resolve_cow_pte(
                        as, area, virtual_page, pte, cow_source, 0) == 0;
                    vm_address_unlock(&as->vm, irq_state);
                    vm_address_unpin(&as->vm);
                    if (resolved) audit_metric_add(AUDIT_METRIC_COW_FAULT, 1);
                    return resolved ? VM_FAULT_RESOLVED : VM_FAULT_INVALID;
                }

                NevaStatus claim_status = vm_fault_page_claim(
                    &as->vm, virtual_page, &claim_id);
                if (claim_status != NEVA_STATUS_OK) {
                    vm_address_unlock(&as->vm, irq_state);
                    vm_address_unpin(&as->vm);
                    return claim_status == NEVA_STATUS_BUSY
                        ? VM_FAULT_RETRY : VM_FAULT_NO_MEMORY;
                }
                int cow_claim = pmm_cow_claim(cow_source);
                if (cow_claim != 0) {
                    (void)vm_fault_page_release(&as->vm, virtual_page,
                                                claim_id);
                    if (cow_claim < 0 && pmm_frame_refcount(cow_source) == 1) {
                        int resolved = mmu_resolve_cow_pte(
                            as, area, virtual_page, pte, cow_source, 0) == 0;
                        vm_address_unlock(&as->vm, irq_state);
                        vm_address_unpin(&as->vm);
                        if (resolved) {
                            audit_metric_add(AUDIT_METRIC_COW_FAULT, 1);
                        }
                        return resolved ? VM_FAULT_RESOLVED : VM_FAULT_INVALID;
                    }
                    vm_address_unlock(&as->vm, irq_state);
                    vm_address_unpin(&as->vm);
                    return cow_claim > 0 ? VM_FAULT_RETRY : VM_FAULT_NO_MEMORY;
                }
                vm_address_unlock(&as->vm, irq_state);

                uintptr_t replacement = vm_failure_test_should_fail(
                    VM_FAILURE_DATA_PAGE) ? 0 : pmm_alloc_committed_page();
                if (replacement != 0) copy_page(replacement, cow_source);

                irq_state = vm_address_lock(&as->vm);
                area = vm_area_find(&as->vm.areas, address);
                int claim_owned = vm_fault_page_release(
                    &as->vm, virtual_page, claim_id);
                uint64_t* rel_pte = claim_owned && area_allows(area,
                                                               VM_ACCESS_WRITE)
                    ? mmu_walk_user_pte(as, virtual_page, 0) : NULL;
                int still_valid = rel_pte != NULL
                    && (*rel_pte & (PTE_VALID | PTE_USER | PTE_SW_COW | PTE_RO))
                           == (PTE_VALID | PTE_USER | PTE_SW_COW | PTE_RO)
                    && (*rel_pte & PTE_BACKING_MASK) == PTE_BACKING_PRIVATE
                    && ((*rel_pte & ((1ULL << 48) - 1) & ~((1ULL << 12) - 1))
                            == cow_source);
                VmFaultResult result = VM_FAULT_INVALID;
                if (still_valid && replacement == 0) {
                    pmm_cow_claim_abort(cow_source);
                    result = VM_FAULT_NO_MEMORY;
                } else if (still_valid
                           && mmu_resolve_cow_pte(as, area, virtual_page,
                                                  rel_pte, cow_source,
                                                  replacement) == 0) {
                    replacement = 0;
                    pmm_cow_claim_commit(cow_source);
                    result = VM_FAULT_RESOLVED;
                } else {
                    pmm_cow_claim_abort(cow_source);
                }
                vm_address_unlock(&as->vm, irq_state);
                vm_address_unpin(&as->vm);
                if (replacement != 0) pmm_free_page(replacement);
                if (result == VM_FAULT_RESOLVED) {
                    audit_metric_add(AUDIT_METRIC_COW_FAULT, 1);
                }
                return result;
            }
        }
    } else if (area_is_lazy_private(area)
               && (as->vm.retained_count == 0U
                   || (as->vm.faulting_count == 0U
                       && vm_retained_find(&as->vm, virtual_page) == 0))) {
        // Single-lock, single-walk anonymous demand-zero fast path: eliminates
        // claim/release pool locks, lock bounce, and 3 redundant PT/VMA walks.
        if (vm_failure_test_should_fail(VM_FAILURE_METADATA)) {
            vm_address_unlock(&as->vm, irq_state);
            vm_address_unpin(&as->vm);
            return VM_FAULT_NO_MEMORY;
        }
        int allocated_tables = 0;
        if (!pte) {
            pte = mmu_walk_user_pte(as, virtual_page, 1);
            allocated_tables = 1;
            if (!pte) {
                mmu_prune_empty_user_tables(
                    as, virtual_page, virtual_page + USER_PAGE_SIZE);
                vm_address_unlock(&as->vm, irq_state);
                vm_address_unpin(&as->vm);
                return VM_FAULT_NO_MEMORY;
            }
        }
        uintptr_t physical = vm_failure_test_should_fail(VM_FAILURE_DATA_PAGE)
            ? 0 : pmm_alloc_committed_page();
        if (physical == 0) {
            if (allocated_tables) {
                mmu_prune_empty_user_tables(
                    as, virtual_page, virtual_page + USER_PAGE_SIZE);
            }
            vm_address_unlock(&as->vm, irq_state);
            vm_address_unpin(&as->vm);
            return VM_FAULT_NO_MEMORY;
        }
        zero_page(physical);
        if ((area->prot & VM_PROT_EXEC) != 0) {
            mmu_sync_instruction_page(physical);
        }
        VmFaultResult result = VM_FAULT_NO_MEMORY;
        if (mmu_map_page_area_pte(as, area, virtual_page, pte, physical,
                                  pte_flags_for_area(area)) == 0) {
            physical = 0;
            result = VM_FAULT_RESOLVED;
        } else {
            mmu_prune_empty_user_tables(
                as, virtual_page, virtual_page + USER_PAGE_SIZE);
        }
        vm_address_unlock(&as->vm, irq_state);
        vm_address_unpin(&as->vm);
        if (physical != 0) pmm_free_page(physical);
        if (result == VM_FAULT_RESOLVED) {
            audit_metric_add(AUDIT_METRIC_MINOR_FAULT, 1);
        }
        return result;
    }
#else
    uintptr_t cow_source = 0;
    if (access == VM_ACCESS_WRITE
        && mmu_get_cow_page(as, virtual_page, &cow_source) == 0) {
        if (pmm_frame_refcount(cow_source) == 1) {
            int resolved = mmu_resolve_cow_page(
                as, virtual_page, cow_source, 0) == 0;
            vm_address_unlock(&as->vm, irq_state);
            vm_address_unpin(&as->vm);
            if (resolved) audit_metric_add(AUDIT_METRIC_COW_FAULT, 1);
            return resolved ? VM_FAULT_RESOLVED : VM_FAULT_INVALID;
        }

        NevaStatus claim_status = vm_fault_page_claim(
            &as->vm, virtual_page, &claim_id);
        if (claim_status != NEVA_STATUS_OK) {
            vm_address_unlock(&as->vm, irq_state);
            vm_address_unpin(&as->vm);
            return claim_status == NEVA_STATUS_BUSY
                ? VM_FAULT_RETRY : VM_FAULT_NO_MEMORY;
        }
        int cow_claim = pmm_cow_claim(cow_source);
        if (cow_claim != 0) {
            (void)vm_fault_page_release(&as->vm, virtual_page, claim_id);
            if (cow_claim < 0 && pmm_frame_refcount(cow_source) == 1) {
                uintptr_t current_source = 0;
                int resolved = mmu_get_cow_page(
                    as, virtual_page, &current_source) == 0
                    && current_source == cow_source
                    && mmu_resolve_cow_page(
                        as, virtual_page, cow_source, 0) == 0;
                vm_address_unlock(&as->vm, irq_state);
                vm_address_unpin(&as->vm);
                if (resolved) audit_metric_add(AUDIT_METRIC_COW_FAULT, 1);
                return resolved ? VM_FAULT_RESOLVED : VM_FAULT_INVALID;
            }
            vm_address_unlock(&as->vm, irq_state);
            vm_address_unpin(&as->vm);
            return cow_claim > 0 ? VM_FAULT_RETRY : VM_FAULT_NO_MEMORY;
        }
        vm_address_unlock(&as->vm, irq_state);

        uintptr_t replacement = vm_failure_test_should_fail(
            VM_FAILURE_DATA_PAGE) ? 0 : pmm_alloc_committed_page();
        if (replacement != 0) copy_page(replacement, cow_source);

        irq_state = vm_address_lock(&as->vm);
        area = vm_area_find(&as->vm.areas, address);
        int claim_owned = vm_fault_page_release(
            &as->vm, virtual_page, claim_id);
        uintptr_t current_source = 0;
        int still_valid = claim_owned && area_allows(area, VM_ACCESS_WRITE)
            && mmu_get_cow_page(as, virtual_page, &current_source) == 0
            && current_source == cow_source;
        VmFaultResult result = VM_FAULT_INVALID;
        if (still_valid && replacement == 0) {
            pmm_cow_claim_abort(cow_source);
            result = VM_FAULT_NO_MEMORY;
        } else if (still_valid
                   && mmu_resolve_cow_page(as, virtual_page, cow_source,
                                           replacement) == 0) {
            replacement = 0;
            pmm_cow_claim_commit(cow_source);
            result = VM_FAULT_RESOLVED;
        } else {
            pmm_cow_claim_abort(cow_source);
        }
        vm_address_unlock(&as->vm, irq_state);
        vm_address_unpin(&as->vm);
        if (replacement != 0) pmm_free_page(replacement);
        if (result == VM_FAULT_RESOLVED) {
            audit_metric_add(AUDIT_METRIC_COW_FAULT, 1);
        }
        return result;
    }

    if (mmu_get_physical(as, virtual_page) != 0
        && (as->vm.retained_count == 0U
            || vm_retained_find(&as->vm, virtual_page) == 0)
        && page_already_satisfies_access(as, virtual_page, access)) {
        vm_address_unlock(&as->vm, irq_state);
        vm_address_unpin(&as->vm);
        return VM_FAULT_RESOLVED;
    }
#endif

#ifndef NEVA_HOST_TEST
    if (area->kind == VM_AREA_VM_OBJECT && area->object != NULL
        && area->accounting != NULL) {
        VmObject* object = (VmObject*)area->object;
        VmAreaBacking* backing = (VmAreaBacking*)area->accounting;
        uint64_t delta = virtual_page - area->start;
        if (!__atomic_load_n(&object->revoked, __ATOMIC_ACQUIRE)
            && delta <= UINT64_MAX - area->backing_offset
            && (object->flags & VM_OBJECT_FLAG_DEVICE_APERTURE) == 0
            && vm_area_backing_acquire(backing) == NEVA_STATUS_OK) {
            uint64_t page_index = (area->backing_offset + delta)
                / USER_PAGE_SIZE;
            int private_write = (access == VM_ACCESS_WRITE
                                 && (area->map_flags & VM_MAP_PRIVATE) != 0);
            uintptr_t existing_phys = mmu_get_physical(as, virtual_page);
            vm_address_unlock(&as->vm, irq_state);

            VmFaultResult vmo_res = VM_FAULT_INVALID;
            if (existing_phys != 0 && private_write) {
                NevaStatus st = vm_object_promote_private_cow(
                    as, address, virtual_page, backing, object, page_index,
                    existing_phys);
                vmo_res = (st == NEVA_STATUS_OK) ? VM_FAULT_RESOLVED
                    : (st == NEVA_STATUS_NO_MEMORY ? VM_FAULT_NO_MEMORY
                                                   : VM_FAULT_INVALID);
            } else if (existing_phys == 0) {
                uintptr_t cached_physical = 0;
                uint64_t cached_generation = 0;
                NevaStatus st = vm_object_resident_acquire(
                    object, page_index, &cached_physical, &cached_generation);
                if (st == NEVA_STATUS_NOT_FOUND
                    && (object->flags & VM_OBJECT_FLAG_ANONYMOUS) != 0) {
                    st = vm_object_anonymous_resident_get_or_alloc(
                        object, page_index, &cached_physical,
                        &cached_generation);
                }
                if (st == NEVA_STATUS_OK) {
                    if (private_write) {
                        st = vm_object_promote_private_cow(
                            as, address, virtual_page, backing, object,
                            page_index, cached_physical);
                    } else {
                        uint64_t obj_irq = spinlock_acquire_irqsave(
                            &object->lock);
                        irq_state = vm_address_lock(&as->vm);
                        area = vm_area_find(&as->vm.areas, address);
                        if (pager_area_matches(area, virtual_page, backing,
                                               object, page_index, access)
                            && !object->revoked
                            && object->generation == cached_generation
                            && mmu_get_physical(as, virtual_page) == 0) {
                            uint64_t pte_flags = pager_cached_pte_flags(area);
                            if (mmu_prepare_user_tables(
                                    as, virtual_page,
                                    virtual_page + USER_PAGE_SIZE) < 0
                                || mmu_map_page(as, virtual_page,
                                                cached_physical,
                                                pte_flags) < 0) {
                                mmu_prune_empty_user_tables(
                                    as, virtual_page,
                                    virtual_page + USER_PAGE_SIZE);
                                st = NEVA_STATUS_NO_MEMORY;
                            }
                        } else if (page_already_satisfies_access(
                                       as, virtual_page, access)) {
                            st = NEVA_STATUS_OK;
                        } else {
                            st = NEVA_STATUS_STALE;
                        }
                        vm_address_unlock(&as->vm, irq_state);
                        spinlock_release(&object->lock);
                        spinlock_irq_restore(obj_irq);
                    }
                    (void)pmm_frame_release(cached_physical);
                }
                vmo_res = (st == NEVA_STATUS_OK) ? VM_FAULT_RESOLVED
                    : (st == NEVA_STATUS_NO_MEMORY ? VM_FAULT_NO_MEMORY
                                                   : VM_FAULT_INVALID);
            }
            vm_area_backing_release(backing);
            vm_address_unpin(&as->vm);
            vm_area_backing_reap_deferred();
            return vmo_res;
        }
    }
#endif

    if (!area_is_lazy_private(area)
        || mmu_get_physical(as, virtual_page) != 0
        || (as->vm.retained_count != 0U
            && vm_retained_find(&as->vm, virtual_page) != 0)) {
        vm_address_unlock(&as->vm, irq_state);
        vm_address_unpin(&as->vm);
        return VM_FAULT_INVALID;
    }
    NevaStatus claim_status = vm_fault_page_claim(
        &as->vm, virtual_page, &claim_id);
    if (claim_status != NEVA_STATUS_OK) {
        vm_address_unlock(&as->vm, irq_state);
        vm_address_unpin(&as->vm);
        return claim_status == NEVA_STATUS_BUSY
            ? VM_FAULT_RETRY : VM_FAULT_NO_MEMORY;
    }
    vm_address_unlock(&as->vm, irq_state);

    uintptr_t physical = vm_failure_test_should_fail(VM_FAILURE_DATA_PAGE)
        ? 0 : pmm_alloc_committed_page();
    if (physical != 0) zero_page(physical);

    irq_state = vm_address_lock(&as->vm);
    area = vm_area_find(&as->vm.areas, address);
    int claim_owned = vm_fault_page_release(
        &as->vm, virtual_page, claim_id);
    int still_valid = claim_owned && area_allows(area, access)
        && area_is_lazy_private(area)
        && mmu_get_physical(as, virtual_page) == 0
        && (as->vm.retained_count == 0U
            || vm_retained_find(&as->vm, virtual_page) == 0);
    VmFaultResult result = VM_FAULT_INVALID;
    if (still_valid && physical == 0) {
        result = VM_FAULT_NO_MEMORY;
    } else if (still_valid) {
        if ((area->prot & VM_PROT_EXEC) != 0) {
            mmu_sync_instruction_page(physical);
        }
        int map_status = mmu_map_page(as, virtual_page, physical,
                                      pte_flags_for_area(area));
        if (map_status == 0) {
            physical = 0;
            result = VM_FAULT_RESOLVED;
        } else {
            mmu_prune_empty_user_tables(
                as, virtual_page, virtual_page + USER_PAGE_SIZE);
            result = VM_FAULT_NO_MEMORY;
        }
    }
    vm_address_unlock(&as->vm, irq_state);
    vm_address_unpin(&as->vm);
    if (physical != 0) pmm_free_page(physical);
    if (result == VM_FAULT_RESOLVED) {
        audit_metric_add(AUDIT_METRIC_MINOR_FAULT, 1);
    }
    return result;
}

VmFaultResult vm_fault_resolve(AddressSpace* as, uintptr_t address,
                               VmAccessType access) {
    if (!as || address >= USER_STACK_TOP
        || (access != VM_ACCESS_READ && access != VM_ACCESS_WRITE
            && access != VM_ACCESS_EXECUTE)) {
        return VM_FAULT_INVALID;
    }
    NevaStatus pin_status = vm_address_pin(&as->vm);
    if (pin_status != NEVA_STATUS_OK) return VM_FAULT_INVALID;

    uint64_t irq_state = vm_address_lock(&as->vm);
    const VmArea* area = vm_area_find(&as->vm.areas, address);
    return vm_fault_resolve_pinned_locked(
        as, address, access, area, irq_state);
}

static const VmArea* vm_fault_try_grow_stack_locked(
        AddressSpace* as, uintptr_t address, uintptr_t user_sp,
        VmAccessType access, VmFaultResult* fail_result_out) {
    if (!as || access == VM_ACCESS_EXECUTE || user_sp == 0
        || user_sp > USER_STACK_TOP) {
        return NULL;
    }
    // Locate the grow-down stack VMA in O(1) via cached stack_area pointer.
    const VmArea* stack = as->vm.areas.stack_area;
    if (!stack || stack->kind != VM_AREA_STACK
        || (stack->attributes & VM_AREA_GROW_DOWN) == 0) {
        stack = NULL;
        for (const VmArea* a = vm_area_lower_bound(&as->vm.areas, address);
             a; a = a->next) {
            if (a->kind == VM_AREA_STACK
                && (a->attributes & VM_AREA_GROW_DOWN) != 0) {
                stack = a;
                break;
            }
        }
    }
    if (!stack || address >= stack->start) return NULL;
    // Allow stack growth only when SP is already at or below the current
    // stack floor (within one page) and the faulting address is near/above SP
    // (512B covers AArch64 stp [sp, #-512]! max pre-indexed offset).
    if (user_sp > stack->start + USER_PAGE_SIZE) return NULL;
    if (address + 512ULL < user_sp) return NULL;

    uintptr_t min_stack_base = USER_STACK_TOP - USER_STACK_MAX_BYTES;
    if (min_stack_base < USER_MMAP_TOP + USER_PAGE_SIZE) {
        min_stack_base = USER_MMAP_TOP + USER_PAGE_SIZE;
    }
    // Reject callers whose active SP is outside the grow-down stack arena
    // (for example, executing on a pthread stack or sigaltstack in mmap).
    if (user_sp < min_stack_base) {
        return NULL;
    }
    uintptr_t target_page = page_floor(address);
    if (target_page < min_stack_base) {
        return NULL;
    }

    const VmArea* grown = NULL;
    NevaStatus st = vm_area_grow_stack_down(
        &as->vm.areas, target_page, min_stack_base, &grown);
    if (st == NEVA_STATUS_OK) {
        return grown;
    }
    if (st == NEVA_STATUS_QUOTA_EXCEEDED || st == NEVA_STATUS_NO_MEMORY) {
        if (fail_result_out) *fail_result_out = VM_FAULT_NO_MEMORY;
    }
    return NULL;
}

void vm_fault_handle_user(NevaThread* thread, uintptr_t address,
                          uintptr_t user_sp, VmAccessType access,
                          int* blocked_out, NevaStatus* pager_status_out,
                          VmFaultResult* fault_result_out) {
    *pager_status_out = NEVA_STATUS_NOT_FOUND;
    *fault_result_out = VM_FAULT_INVALID;
    if (!thread || !thread->address_space || !blocked_out || *blocked_out
        || address >= USER_STACK_TOP
        || (access != VM_ACCESS_READ && access != VM_ACCESS_WRITE
            && access != VM_ACCESS_EXECUTE)) {
        return;
    }

    AddressSpace* as = thread->address_space;
    NevaStatus pin_status = vm_address_pin(&as->vm);
    if (pin_status != NEVA_STATUS_OK) {
        *pager_status_out = pin_status;
        return;
    }

    uint64_t irq_state = vm_address_lock(&as->vm);
    const VmArea* area = vm_area_find(&as->vm.areas, address);
    if (!area || (area->kind == VM_AREA_GUARD
                  && area->owner_id == VM_OWNER_STACK_GUARD)) {
        const VmArea* grown = vm_fault_try_grow_stack_locked(
            as, address, user_sp, access, fault_result_out);
        if (grown) {
            area = grown;
        } else if (!area || area->kind == VM_AREA_GUARD) {
            vm_address_unlock(&as->vm, irq_state);
            vm_address_unpin(&as->vm);
            return;
        }
    }
    if (area->kind == VM_AREA_VM_OBJECT) {
        NevaStatus pager_status = vm_fault_admit_pager_pinned_locked(
            thread, as, address, access, area, irq_state, blocked_out);
        *pager_status_out = pager_status;
        if (pager_status != NEVA_STATUS_OK
            && pager_status != NEVA_STATUS_WOULD_BLOCK) {
            *fault_result_out = vm_fault_resolve(as, address, access);
        }
        return;
    }

    *fault_result_out = vm_fault_resolve_pinned_locked(
        as, address, access, area, irq_state);
}

#ifndef NEVA_HOST_TEST
// Cap concurrent non-preemptible kernel pager spin-waiters strictly below
// online_cpus so at least one CPU always remains schedulable for EL0 pagers.
static volatile uint32_t g_vm_user_pager_waiters = 0U;

static uint32_t vm_user_online_cpu_count(void) {
    uint32_t online = 0U;
    for (uint32_t cpu = 0U; cpu < g_cpu_count && cpu < MAX_CPUS; cpu++) {
        if (__atomic_load_n(&g_cpu_locals[cpu].online, __ATOMIC_ACQUIRE)) {
            online++;
        }
    }
    return online;
}

static int vm_user_pager_wait_try_acquire(void) {
    uint32_t online = vm_user_online_cpu_count();
    if (online <= 1U) return 0;
    uint32_t limit = online - 1U;
    uint32_t cur = __atomic_load_n(&g_vm_user_pager_waiters, __ATOMIC_ACQUIRE);
    while (cur < limit) {
        if (__atomic_compare_exchange_n(
                &g_vm_user_pager_waiters, &cur, cur + 1U, 0,
                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            return 1;
        }
    }
    return 0;
}

static void vm_user_pager_wait_release(void) {
    __atomic_fetch_sub(&g_vm_user_pager_waiters, 1U, __ATOMIC_RELEASE);
}
#else
static int vm_user_pager_wait_try_acquire(void) {
    return 1;
}

static void vm_user_pager_wait_release(void) {}
#endif

static uintptr_t vm_user_current_sp(const AddressSpace* as) {
    NevaThread* current = scheduler_current_thread();
    if (!current || current->address_space != as || !current->k_stack) {
        return 0;
    }
    // Both AArch64 and MIPS32 reserve the top TrapFrame slot of every user
    // thread's 16 KiB kernel stack for its active EL0 exception/syscall frame.
    const TrapFrame* frame = (const TrapFrame*)(const void*)(
        (const uint8_t*)current->k_stack + 16384U - sizeof(TrapFrame));
    if (!arch_trap_frame_is_user(frame)) {
        return 0;
    }
    return arch_trap_frame_user_sp(frame);
}

static NevaStatus vm_user_prepare_pager_page(AddressSpace* as,
                                             uintptr_t virtual_page,
                                             VmAccessType access) {
    uint64_t irq_state = vm_address_lock(&as->vm);
    const VmArea* area = vm_area_find(&as->vm.areas, virtual_page);
    if (!area || area->kind != VM_AREA_VM_OBJECT || !area->object
        || !area->accounting || !area_allows(area, access)) {
        vm_address_unlock(&as->vm, irq_state);
        return NEVA_STATUS_FAULT;
    }
    uint64_t delta = virtual_page - area->start;
    if (delta > UINT64_MAX - area->backing_offset) {
        vm_address_unlock(&as->vm, irq_state);
        return NEVA_STATUS_FAULT;
    }
    VmAreaBacking* backing = (VmAreaBacking*)area->accounting;
    NevaStatus backing_status = vm_area_backing_acquire(backing);
    if (backing_status != NEVA_STATUS_OK) {
        vm_address_unlock(&as->vm, irq_state);
        return NEVA_STATUS_FAULT;
    }
    VmObject* object = (VmObject*)area->object;
    PagerObject* pager = object->pager;
    if (!pager || (object->flags & VM_OBJECT_FLAG_PAGER_BACKED) == 0) {
        vm_address_unlock(&as->vm, irq_state);
        vm_area_backing_release(backing);
        vm_area_backing_reap_deferred();
        return NEVA_STATUS_FAULT;
    }
    uint64_t page_index = (area->backing_offset + delta) / USER_PAGE_SIZE;
    int is_shared = (area->map_flags & VM_MAP_SHARED) != 0;
    uintptr_t mapped_vmo = mmu_get_vmo_physical(as, virtual_page);
    object_acquire(&pager->base);
    vm_address_unlock(&as->vm, irq_state);

    NevaThread* current = scheduler_current_thread();
    NevaStatus status = NEVA_STATUS_FAULT;

    if (is_shared && access == VM_ACCESS_WRITE && mapped_vmo != 0) {
        int wait_slot = 0;
#ifndef NEVA_HOST_TEST
        uint64_t deadline = timekeeping_deadline_after_ms_ns(
            VM_USER_PAGER_TIMEOUT_MS);
#endif
        for (uint32_t attempt = 0U; attempt < 64U; attempt++) {
            NevaStatus dirty_st = pager_mark_shared_dirty(
                current, as, virtual_page, backing, object, page_index,
                mapped_vmo);
            if (dirty_st == NEVA_STATUS_OK) {
                status = NEVA_STATUS_OK;
                break;
            }
            if (dirty_st == NEVA_STATUS_STALE) {
                status = NEVA_STATUS_BUSY;
                break;
            }
            if (dirty_st != NEVA_STATUS_WOULD_BLOCK) {
                status = NEVA_STATUS_FAULT;
                break;
            }
            if (!wait_slot) {
                if (!vm_user_pager_wait_try_acquire()) {
                    status = NEVA_STATUS_FAULT;
                    break;
                }
                wait_slot = 1;
            }
#ifndef NEVA_HOST_TEST
            if ((current && __atomic_load_n(&current->state, __ATOMIC_ACQUIRE)
                     >= THREAD_DYING)
                || !pager_binding_is_live(pager)
                || timekeeping_monotonic_ns() >= deadline) {
                status = NEVA_STATUS_FAULT;
                break;
            }
            arch_cpu_wait_event();
#else
            break;
#endif
        }
        if (wait_slot) vm_user_pager_wait_release();
        object_release(&pager->base);
        vm_area_backing_release(backing);
        vm_area_backing_reap_deferred();
        return status;
    }

    // Check if the page is already resident (race or needs mapping first).
    uint64_t obj_irq = spinlock_acquire_irqsave(&object->lock);
    int out_of_bounds = object->revoked
        || page_index >= object->size_bytes / USER_PAGE_SIZE;
    int already_resident = !out_of_bounds
        && vm_object_resident_find_locked(
               object, object->generation, page_index) != NULL;
    spinlock_release(&object->lock);
    spinlock_irq_restore(obj_irq);

    if (out_of_bounds) {
        object_release(&pager->base);
        vm_area_backing_release(backing);
        vm_area_backing_reap_deferred();
        return NEVA_STATUS_FAULT;
    }
    if (already_resident) {
        object_release(&pager->base);
        vm_area_backing_release(backing);
        vm_area_backing_reap_deferred();
        return NEVA_STATUS_BUSY;
    }

    if (current && pager->service_domain == (NevaObject*)current->service_domain) {
        uint64_t pager_irq = spinlock_acquire_irqsave(&pager->lock);
        if (pager->recursion_rejects != UINT64_MAX) {
            pager->recursion_rejects++;
        }
        spinlock_release(&pager->lock);
        spinlock_irq_restore(pager_irq);
        object_release(&pager->base);
        vm_area_backing_release(backing);
        vm_area_backing_reap_deferred();
        return NEVA_STATUS_FAULT;
    }

    if (!vm_user_pager_wait_try_acquire()) {
        object_release(&pager->base);
        vm_area_backing_release(backing);
        vm_area_backing_reap_deferred();
        return NEVA_STATUS_FAULT;
    }

    int dep_admitted = 0;
    if (current && current->service_pager_id != 0) {
        NevaStatus dep = pager_dependency_admit(
            current, current->service_pager_id, pager->pager_id);
        if (dep != NEVA_STATUS_OK) {
            vm_user_pager_wait_release();
            object_release(&pager->base);
            vm_area_backing_release(backing);
            vm_area_backing_reap_deferred();
            return NEVA_STATUS_FAULT;
        }
        dep_admitted = 1;
    }

    PagerRequestSnapshot snapshot = { 0 };
    NevaStatus req_st = pager_request_begin(
        pager, object, page_index, pager_access_from_vm(access), &snapshot);
    if (req_st == NEVA_STATUS_ALREADY_EXISTS || req_st == NEVA_STATUS_BUSY) {
        vm_user_pager_wait_release();
        if (dep_admitted) pager_dependency_release(current);
        object_release(&pager->base);
        vm_area_backing_release(backing);
        vm_area_backing_reap_deferred();
        return NEVA_STATUS_BUSY;
    }
    if (req_st != NEVA_STATUS_OK) {
        vm_user_pager_wait_release();
        if (dep_admitted) pager_dependency_release(current);
        object_release(&pager->base);
        vm_area_backing_release(backing);
        vm_area_backing_reap_deferred();
        return req_st == NEVA_STATUS_NO_MEMORY
            ? NEVA_STATUS_NO_MEMORY : NEVA_STATUS_FAULT;
    }

    if (snapshot.created) {
        NevaStatus pub = pager_request_publish(&snapshot);
        if (pub != NEVA_STATUS_OK) {
            pager_request_snapshot_release(&snapshot);
            vm_user_pager_wait_release();
            if (dep_admitted) pager_dependency_release(current);
            object_release(&pager->base);
            vm_area_backing_release(backing);
            vm_area_backing_reap_deferred();
            return NEVA_STATUS_FAULT;
        }
    }

#ifndef NEVA_HOST_TEST
    uint64_t deadline = timekeeping_deadline_after_ms_ns(
        VM_USER_PAGER_TIMEOUT_MS);
    while (__atomic_load_n(&snapshot.request->state, __ATOMIC_ACQUIRE)
           != PAGER_REQUEST_STATE_TERMINAL) {
        if (current && __atomic_load_n(&current->state, __ATOMIC_ACQUIRE)
                >= THREAD_DYING) {
            break;
        }
        if (!pager_binding_is_live(pager)) {
            pager_object_retire_binding(pager, NULL);
            break;
        }
        if (timekeeping_monotonic_ns() >= deadline) break;
        arch_cpu_wait_event();
    }
#endif
    vm_user_pager_wait_release();

    int terminal = __atomic_load_n(&snapshot.request->state, __ATOMIC_ACQUIRE)
        == PAGER_REQUEST_STATE_TERMINAL;
    NevaStatus term_status = terminal
        ? snapshot.request->terminal_status : NEVA_STATUS_TIMED_OUT;
    pager_request_snapshot_release(&snapshot);
    if (dep_admitted) pager_dependency_release(current);
    object_release(&pager->base);
    vm_area_backing_release(backing);
    vm_area_backing_reap_deferred();

    if (term_status == NEVA_STATUS_OK) {
        irq_state = vm_address_lock(&as->vm);
        uintptr_t translated = 0;
        int ready = mmu_translate_user(
            as, virtual_page, access == VM_ACCESS_WRITE, &translated) == 0;
        vm_address_unlock(&as->vm, irq_state);
        return ready ? NEVA_STATUS_OK : NEVA_STATUS_BUSY;
    }
    if (term_status == NEVA_STATUS_CANCELLED) {
        return NEVA_STATUS_BUSY;
    }
    return NEVA_STATUS_FAULT;
}

static NevaStatus validate_vma_range_locked(AddressSpace* as,
                                            uintptr_t address,
                                            uintptr_t end,
                                            VmAccessType access) {
    uintptr_t user_sp = vm_user_current_sp(as);
    uintptr_t cursor = address;
    while (cursor < end) {
        const VmArea* area = vm_area_find(&as->vm.areas, cursor);
        if (!area || (area->kind == VM_AREA_GUARD
                      && area->owner_id == VM_OWNER_STACK_GUARD)) {
            VmFaultResult grow_fail = VM_FAULT_INVALID;
            const VmArea* grown = vm_fault_try_grow_stack_locked(
                as, cursor, user_sp, access, &grow_fail);
            if (grown) {
                area = grown;
            } else if (grow_fail == VM_FAULT_NO_MEMORY) {
                return NEVA_STATUS_NO_MEMORY;
            } else {
                return NEVA_STATUS_FAULT;
            }
        }
        if (!area_allows(area, access)) return NEVA_STATUS_FAULT;
        cursor = area->end < end ? area->end : end;
    }
    return NEVA_STATUS_OK;
}

NevaStatus vm_user_range_prepare(AddressSpace* as, uintptr_t address,
                                 size_t size, int write_access) {
    if (!as) return NEVA_STATUS_INVALID_ARGUMENT;
    if (size == 0) return NEVA_STATUS_OK;
    if (address >= USER_STACK_TOP || size > USER_STACK_TOP - address) {
        return NEVA_STATUS_FAULT;
    }
    uintptr_t end = address + size;
    NevaStatus status = vm_address_pin(&as->vm);
    if (status != NEVA_STATUS_OK) return status;

    VmAccessType access = write_access ? VM_ACCESS_WRITE : VM_ACCESS_READ;
    uint64_t irq_state = vm_address_lock(&as->vm);
    status = validate_vma_range_locked(as, address, end, access);
    if (status != NEVA_STATUS_OK) {
        vm_address_unlock(&as->vm, irq_state);
        vm_address_unpin(&as->vm);
        return status;
    }

    // NV-M15: Scan already-resident pages under the SAME lock hold so the
    // common hot path completes in 1 lock acquisition instead of N+1.
    uintptr_t page = page_floor(address);
    const uint32_t max_retries = 64U;
    while (page < end) {
        uintptr_t translated = 0;
        if (mmu_translate_user(as, page, write_access, &translated) == 0) {
            if (page > UINTPTR_MAX - USER_PAGE_SIZE) break;
            page += USER_PAGE_SIZE;
            continue;
        }
        vm_address_unlock(&as->vm, irq_state);

        uint32_t retries = 0U;
        uint32_t pager_rounds = 0U;
        for (;;) {
            VmFaultResult result = vm_fault_resolve(as, page, access);
            if (result == VM_FAULT_RESOLVED) {
                irq_state = vm_address_lock(&as->vm);
                int satisfied = mmu_translate_user(
                    as, page, write_access, &translated) == 0;
                vm_address_unlock(&as->vm, irq_state);
                if (satisfied) break;
                // Clean shared writable pager page mapped RO: promote to dirty.
                if (++pager_rounds > 8U) {
                    vm_address_unpin(&as->vm);
                    return NEVA_STATUS_FAULT;
                }
                NevaStatus pager_st = vm_user_prepare_pager_page(
                    as, page, access);
                if (pager_st == NEVA_STATUS_OK) break;
                if (pager_st == NEVA_STATUS_BUSY) continue;
                vm_address_unpin(&as->vm);
                return pager_st;
            }
            if (result == VM_FAULT_RETRY) {
                if (++retries >= max_retries) {
                    vm_address_unpin(&as->vm);
                    return NEVA_STATUS_BUSY;
                }
#ifndef NEVA_HOST_TEST
                arch_cpu_wait_event();
#endif
                continue;
            }
            if (result == VM_FAULT_INVALID && ++pager_rounds <= 8U) {
                NevaStatus pager_st = vm_user_prepare_pager_page(
                    as, page, access);
                if (pager_st == NEVA_STATUS_OK) break;
                if (pager_st == NEVA_STATUS_BUSY) continue;
                vm_address_unpin(&as->vm);
                return pager_st;
            }
            vm_address_unpin(&as->vm);
            return result == VM_FAULT_NO_MEMORY
                ? NEVA_STATUS_NO_MEMORY : NEVA_STATUS_FAULT;
        }
        if (page > UINTPTR_MAX - USER_PAGE_SIZE) {
            vm_address_unpin(&as->vm);
            return NEVA_STATUS_OK;
        }
        page += USER_PAGE_SIZE;
        irq_state = vm_address_lock(&as->vm);
    }
    vm_address_unlock(&as->vm, irq_state);
    vm_address_unpin(&as->vm);
    return NEVA_STATUS_OK;
}

size_t vm_user_accessible_prefix(AddressSpace* as, uintptr_t address,
                                 size_t maximum, int write_access) {
    if (!as || maximum == 0 || address >= USER_STACK_TOP) return 0;
    size_t bounded = maximum;
    if (bounded > USER_STACK_TOP - address) {
        bounded = USER_STACK_TOP - address;
    }
    if (vm_address_pin(&as->vm) != NEVA_STATUS_OK) return 0;
    uint64_t irq_state = vm_address_lock(&as->vm);
    uintptr_t cursor = address;
    uintptr_t end = address + bounded;
    VmAccessType access = write_access ? VM_ACCESS_WRITE : VM_ACCESS_READ;
    while (cursor < end) {
        const VmArea* area = vm_area_find(&as->vm.areas, cursor);
        if (!area_allows(area, access)) break;
        cursor = area->end < end ? area->end : end;
    }
    vm_address_unlock(&as->vm, irq_state);
    vm_address_unpin(&as->vm);
    return (size_t)(cursor - address);
}
