#include "vm_object.h"

#include <stddef.h>

#include "frame_grant.h"
#include "mmu.h"
#include "pager_object.h"
#include "pager_request.h"
#include "vm_writeback.h"
#include "pmm.h"
#include "thread.h"
#include "vm.h"

extern void* kmalloc(size_t size);
extern void kfree(void* pointer);

static inline AddressSpace* vm_object_space_from_owner(void* owner_state) {
    if (!owner_state) return NULL;
    return (AddressSpace*)((uint8_t*)owner_state - offsetof(AddressSpace, vm));
}

void vm_object_space_set_release(VmObjectSpaceSet* set) {
    if (!set) return;
    if (set->spaces) {
        while (set->count > 0) {
            AddressSpace* as = set->spaces[--set->count];
            vm_address_unpin(&as->vm);
        }
        if (set->spaces != set->inline_spaces) {
            kfree(set->spaces);
        }
    }
    set->spaces = NULL;
    set->count = 0;
    set->rmap_generation = 0;
}

static NevaStatus vm_object_collect_into(VmObject* object,
                                         AddressSpace** spaces,
                                         uint32_t capacity,
                                         uint32_t* count_out,
                                         uint64_t* gen_out) {
    uint32_t count = 0;
    NevaStatus status = NEVA_STATUS_OK;
    uint64_t rmap_irq = spinlock_acquire_irqsave(&object->rmap_lock);
    uint64_t gen = object->rmap_generation;
    for (const VmArea* area = object->rmap_head; area; area = area->rmap_next) {
        AddressSpace* as = vm_object_space_from_owner(area->rmap_owner);
        if (!as) continue;
        int duplicate = 0;
        for (uint32_t i = 0; i < count; i++) {
            if (spaces[i] == as) {
                duplicate = 1;
                break;
            }
        }
        if (duplicate) continue;
        if (count >= capacity) {
            status = NEVA_STATUS_LIMIT_REACHED;
            break;
        }
        if (vm_address_pin(&as->vm) != NEVA_STATUS_OK) {
            status = NEVA_STATUS_BUSY;
            break;
        }
        spaces[count++] = as;
    }
    spinlock_release(&object->rmap_lock);
    spinlock_irq_restore(rmap_irq);

    if (status != NEVA_STATUS_OK) {
        while (count > 0) {
            vm_address_unpin(&spaces[--count]->vm);
        }
        return status;
    }
    *count_out = count;
    *gen_out = gen;
    return NEVA_STATUS_OK;
}

NevaStatus vm_object_space_set_collect(VmObject* object,
                                       VmObjectSpaceSet* set) {
    if (!object || !set) return NEVA_STATUS_INVALID_ARGUMENT;
    set->spaces = set->inline_spaces;
    set->count = 0;
    set->rmap_generation = 0;
    NevaStatus status = vm_object_collect_into(
        object, set->inline_spaces, VM_OBJECT_STACK_SPACES,
        &set->count, &set->rmap_generation);
    if (status != NEVA_STATUS_LIMIT_REACHED) {
        if (status != NEVA_STATUS_OK) set->spaces = NULL;
        return status;
    }
    uint32_t cap = __atomic_load_n(&object->rmap_vma_count, __ATOMIC_ACQUIRE);
    if (cap <= VM_OBJECT_STACK_SPACES) cap = VM_OBJECT_STACK_SPACES + 16U;
    if (cap > NEVA_MAX_THREADS) cap = NEVA_MAX_THREADS;
    AddressSpace** heap_spaces = (AddressSpace**)kmalloc(
        sizeof(AddressSpace*) * cap);
    if (!heap_spaces) {
        set->spaces = NULL;
        return NEVA_STATUS_NO_MEMORY;
    }
    set->spaces = heap_spaces;
    status = vm_object_collect_into(
        object, heap_spaces, cap,
        &set->count, &set->rmap_generation);
    if (status == NEVA_STATUS_LIMIT_REACHED && cap < NEVA_MAX_THREADS) {
        kfree(heap_spaces);
        heap_spaces = (AddressSpace**)kmalloc(
            sizeof(AddressSpace*) * NEVA_MAX_THREADS);
        if (!heap_spaces) {
            set->spaces = NULL;
            set->count = 0;
            return NEVA_STATUS_NO_MEMORY;
        }
        set->spaces = heap_spaces;
        status = vm_object_collect_into(
            object, heap_spaces, NEVA_MAX_THREADS,
            &set->count, &set->rmap_generation);
    }
    if (status != NEVA_STATUS_OK) {
        kfree(heap_spaces);
        set->spaces = NULL;
        set->count = 0;
    }
    return status;
}

static VmObjectResidentPage* truncate_resident_find(
        VmObject* object, uint64_t generation, uint64_t page_index) {
    return vm_object_resident_find_locked(object, generation, page_index);
}

static NevaStatus truncate_space_suffix(
        VmObject* object, AddressSpace* address_space,
        uint64_t old_generation, uint64_t new_size, int commit) {
    uint64_t vm_irq_state = vm_address_lock(&address_space->vm);
    NevaStatus status = NEVA_STATUS_OK;
    for (const VmArea* area = address_space->vm.areas.head;
         area; area = area->next) {
        if (area->kind != VM_AREA_VM_OBJECT || area->object != object) {
            continue;
        }
        uint64_t area_length = area->end - area->start;
        if (area->backing_offset >= new_size) {
            area_length = 0;
        } else {
            uint64_t retained = new_size - area->backing_offset;
            if (retained >= area_length) continue;
            area_length = retained;
        }
        uintptr_t first = area->start + (uintptr_t)area_length;
        if (commit) {
            if (first < area->end) {
#ifdef NEVA_HOST_TEST
                for (uintptr_t virtual_page = first;
                     virtual_page < area->end;
                     virtual_page += USER_PAGE_SIZE) {
                    if (mmu_get_physical(address_space, virtual_page) != 0) {
                        (void)mmu_unmap_page(address_space, virtual_page);
                    }
                }
#else
                mmu_unmap_range(address_space, first, area->end);
#endif
                mmu_prune_empty_user_tables(address_space, first, area->end);
            }
            continue;
        }
        for (uintptr_t virtual_page = first;
             virtual_page < area->end; virtual_page += USER_PAGE_SIZE) {
            uintptr_t physical = mmu_get_vmo_physical(
                address_space, virtual_page);
            if (physical == 0) continue;
            uint64_t page_index = (area->backing_offset
                + (virtual_page - area->start)) / USER_PAGE_SIZE;
            VmObjectResidentPage* resident = truncate_resident_find(
                object, old_generation, page_index);
            if (!resident || resident->physical_address != physical) {
                status = NEVA_STATUS_BAD_STATE;
                break;
            }
            if (resident->eviction_mappings == UINT32_MAX) {
                status = NEVA_STATUS_LIMIT_REACHED;
                break;
            }
            resident->eviction_mappings++;
        }
        if (status != NEVA_STATUS_OK) break;
    }
    vm_address_unlock(&address_space->vm, vm_irq_state);
    return status;
}

static void truncate_mapping_counts_reset(VmObject* object) {
    for (VmObjectResidentPage* page = object->resident;
         page; page = page->next) {
        page->eviction_mappings = 0;
    }
}

NevaStatus vm_object_truncate(VmObject* object, uint64_t offset,
                              uint64_t length, uint64_t new_size,
                              uint64_t expected_generation,
                              uint64_t* evicted_pages_out) {
    if (!object || !object->pager || !evicted_pages_out
        || *evicted_pages_out != 0 || length == 0
        || new_size > NEVA_VMO_MAX_SIZE
        || (offset & (USER_PAGE_SIZE - 1U)) != 0
        || (length & (USER_PAGE_SIZE - 1U)) != 0
        || (new_size & (USER_PAGE_SIZE - 1U)) != 0
        || offset > UINT64_MAX - length) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }

    VmObjectSpaceSet space_set = { 0 };
    NevaStatus status = NEVA_STATUS_BUSY;
    PagerRequestRecord* cancelled[PAGER_REQUEST_MAX_IN_FLIGHT] = { 0 };
    uint32_t cancelled_count = 0;
    VmObjectResidentPage* evicted = NULL;
    uint64_t evicted_pages = 0;

    for (uint32_t attempt = 0; attempt < 8U; attempt++) {
        cancelled_count = 0;
        evicted = NULL;
        evicted_pages = 0;
        status = vm_object_space_set_collect(object, &space_set);
        if (status != NEVA_STATUS_OK) return status;

        uint64_t object_irq_state = spinlock_acquire_irqsave(&object->lock);
        uint64_t pager_irq_state = spinlock_acquire_irqsave(
            &object->pager->lock);
        uint64_t old_size = object->size_bytes;
        uint64_t new_generation = object->generation + 1U;
        uint64_t new_page_count = new_size / USER_PAGE_SIZE;
        int retry = 0;

        if (__atomic_load_n(&object->rmap_generation, __ATOMIC_ACQUIRE)
            != space_set.rmap_generation) {
            retry = 1;
        } else if (expected_generation == 0
                   || expected_generation != object->generation
                   || object->pager_generation != object->pager->generation) {
            status = NEVA_STATUS_STALE;
        } else if ((object->flags & VM_OBJECT_FLAG_RESIZABLE) == 0
                   || (new_size < old_size
                       && (object->seals & VM_OBJECT_SEAL_SHRINK) != 0)) {
            status = NEVA_STATUS_ACCESS_DENIED;
        } else if (object->generation == UINT64_MAX) {
            status = NEVA_STATUS_LIMIT_REACHED;
        } else if (new_size > old_size) {
            if ((object->seals & VM_OBJECT_SEAL_GROW) != 0) {
                status = NEVA_STATUS_ACCESS_DENIED;
            } else if (offset != old_size || length != new_size - old_size) {
                status = NEVA_STATUS_INVALID_ARGUMENT;
            }
        } else if (new_size == old_size || offset != new_size
                   || length != old_size - new_size) {
            status = NEVA_STATUS_INVALID_ARGUMENT;
        }

        if (!retry && status == NEVA_STATUS_OK && new_size > old_size) {
            for (PagerRequestRecord* request = object->pager->requests;
                 request; request = request->next) {
                if (request->object != object
                    || request->state == PAGER_REQUEST_STATE_TERMINAL) {
                    continue;
                }
                if (request->object_generation != expected_generation) {
                    status = NEVA_STATUS_BAD_STATE;
                    break;
                }
                if (request->state != PAGER_REQUEST_STATE_ACTIVE) {
                    status = NEVA_STATUS_BUSY;
                    break;
                }
            }
            if (status == NEVA_STATUS_OK) {
                for (PagerRequestRecord* request = object->pager->requests;
                     request; request = request->next) {
                    if (request->object != object
                        || request->state != PAGER_REQUEST_STATE_ACTIVE) {
                        continue;
                    }
                    request->object_generation = new_generation;
                    if (request->grant) {
                        request->grant->object_generation = new_generation;
                    }
                    for (PagerRequestWaiter* waiter = request->wait_head;
                         waiter; waiter = waiter->next) {
                        waiter->object_generation = new_generation;
                    }
                }
                for (PagerWritebackRecord* wb = object->pager->writebacks;
                     wb; wb = wb->next) {
                    if (wb->object != object) continue;
                    wb->object_generation = new_generation;
                    if (wb->grant) {
                        wb->grant->object_generation = new_generation;
                    }
                }
                for (VmObjectResidentPage* page = object->resident;
                     page; page = page->next) {
                    page->object_generation = new_generation;
                }
                object->size_bytes = new_size;
                object->generation = new_generation;
            }
            spinlock_release(&object->pager->lock);
            spinlock_irq_restore(pager_irq_state);
            spinlock_release(&object->lock);
            spinlock_irq_restore(object_irq_state);
            vm_object_space_set_release(&space_set);
            if (status == NEVA_STATUS_OK) *evicted_pages_out = 0;
            return status;
        }

        if (!retry && status == NEVA_STATUS_OK) {
            for (PagerRequestRecord* request = object->pager->requests;
                 request; request = request->next) {
                if (request->object != object
                    || request->state == PAGER_REQUEST_STATE_TERMINAL) {
                    continue;
                }
                if (request->object_generation != expected_generation) {
                    status = NEVA_STATUS_BAD_STATE;
                    break;
                }
                if (request->state != PAGER_REQUEST_STATE_ACTIVE) {
                    status = NEVA_STATUS_BUSY;
                    break;
                }
                if (request->page_index >= new_page_count) {
                    if (cancelled_count >= PAGER_REQUEST_MAX_IN_FLIGHT) {
                        status = NEVA_STATUS_LIMIT_REACHED;
                        break;
                    }
                    cancelled[cancelled_count++] = request;
                }
            }
        }

        if (!retry && status == NEVA_STATUS_OK) {
            truncate_mapping_counts_reset(object);
            for (uint32_t index = 0; index < space_set.count; index++) {
                status = truncate_space_suffix(
                    object, space_set.spaces[index],
                    expected_generation, new_size, 0);
                if (status != NEVA_STATUS_OK) break;
            }
            if (status == NEVA_STATUS_OK
                && __atomic_load_n(&object->rmap_generation, __ATOMIC_ACQUIRE)
                       != space_set.rmap_generation) {
                retry = 1;
            }
        }

        if (!retry && status == NEVA_STATUS_OK) {
            for (VmObjectResidentPage* page = object->resident;
                 page; page = page->next) {
                if (page->object_generation != expected_generation) {
                    status = NEVA_STATUS_BAD_STATE;
                    break;
                }
                if (page->page_index < new_page_count) continue;
                uint64_t expected_references = 1U + page->eviction_mappings;
                if (page->dirty_generation != 0
                    || page->pending_dirty_generation != 0
                    || page->writeback_generation != 0
                    || pmm_frame_refcount(page->physical_address)
                        != expected_references
                    || pmm_frame_pincount(page->physical_address) != 0) {
                    status = NEVA_STATUS_BUSY;
                    break;
                }
                evicted_pages++;
            }
        }
        if (!retry && status == NEVA_STATUS_OK
            && (object->resident_pages < evicted_pages
                || object->pager->resident_pages < evicted_pages)) {
            status = NEVA_STATUS_BAD_STATE;
        }

        if (!retry && status == NEVA_STATUS_OK) {
            for (PagerRequestRecord* request = object->pager->requests;
                 request; request = request->next) {
                if (request->object != object
                    || request->state != PAGER_REQUEST_STATE_ACTIVE) {
                    continue;
                }
                if (request->page_index >= new_page_count) {
                    request->state = PAGER_REQUEST_STATE_TERMINATING;
                    continue;
                }
                request->object_generation = new_generation;
                if (request->grant) {
                    request->grant->object_generation = new_generation;
                }
                for (PagerRequestWaiter* waiter = request->wait_head;
                     waiter; waiter = waiter->next) {
                    waiter->object_generation = new_generation;
                }
            }

            for (uint32_t index = 0; index < space_set.count; index++) {
                status = truncate_space_suffix(
                    object, space_set.spaces[index],
                    expected_generation, new_size, 1);
                if (status != NEVA_STATUS_OK) break;
            }
        }

        if (!retry && status == NEVA_STATUS_OK) {
            VmObjectResidentPage* page = object->resident;
            while (page) {
                VmObjectResidentPage* next = page->next;
                page->eviction_mappings = 0;
                if (page->page_index >= new_page_count) {
                    vm_object_resident_unlink_locked(object, page);
                    page->next = evicted;
                    evicted = page;
                } else {
                    page->object_generation = new_generation;
                }
                page = next;
            }
            object->resident_pages -= evicted_pages;
            object->pager->resident_pages -= evicted_pages;
            pager_object_record_evictions_locked(object->pager, evicted_pages);
            object->size_bytes = new_size;
            object->generation = new_generation;
        } else {
            truncate_mapping_counts_reset(object);
        }
        spinlock_release(&object->pager->lock);
        spinlock_irq_restore(pager_irq_state);
        spinlock_release(&object->lock);
        spinlock_irq_restore(object_irq_state);

        if (!retry) break;
        vm_object_space_set_release(&space_set);
        status = NEVA_STATUS_BUSY;
    }

    while (evicted) {
        VmObjectResidentPage* next = evicted->next;
        (void)pmm_frame_release(evicted->physical_address);
        kfree(evicted);
        evicted = next;
    }
    if (status == NEVA_STATUS_OK) {
        for (uint32_t index = 0; index < cancelled_count; index++) {
            NevaStatus cancel_status = pager_request_finish_truncate(
                object->pager, cancelled[index]);
            if (cancel_status != NEVA_STATUS_OK) {
                status = NEVA_STATUS_BAD_STATE;
            }
        }
        *evicted_pages_out = evicted_pages;
    }
    vm_object_space_set_release(&space_set);
    return status;
}

static NevaStatus evict_space_single_page(
        VmObject* object, AddressSpace* address_space,
        uint64_t page_index, uintptr_t expected_physical,
        uint32_t* mappings_out, int commit) {
    uint64_t page_offset = page_index * USER_PAGE_SIZE;
    uint64_t vm_irq_state = vm_address_lock(&address_space->vm);
    NevaStatus status = NEVA_STATUS_OK;
    for (const VmArea* area = address_space->vm.areas.head;
         area; area = area->next) {
        if (area->kind != VM_AREA_VM_OBJECT || area->object != object) {
            continue;
        }
        uint64_t area_length = area->end - area->start;
        if (page_offset < area->backing_offset
            || page_offset - area->backing_offset >= area_length) {
            continue;
        }
        uintptr_t virtual_page = area->start
            + (uintptr_t)(page_offset - area->backing_offset);
        uintptr_t physical = mmu_get_vmo_physical(address_space, virtual_page);
        if (physical == 0) continue;
        if (physical != expected_physical) {
            status = NEVA_STATUS_BAD_STATE;
            break;
        }
        if (commit) {
#ifdef NEVA_HOST_TEST
            (void)mmu_unmap_page(address_space, virtual_page);
#else
            mmu_unmap_range(address_space, virtual_page,
                            virtual_page + USER_PAGE_SIZE);
#endif
            mmu_prune_empty_user_tables(
                address_space, virtual_page, virtual_page + USER_PAGE_SIZE);
        } else {
            if (*mappings_out == UINT32_MAX) {
                status = NEVA_STATUS_LIMIT_REACHED;
                break;
            }
            (*mappings_out)++;
        }
    }
    vm_address_unlock(&address_space->vm, vm_irq_state);
    return status;
}

int vm_object_evict_mapped_clean_page(VmObject* object,
                                      uint64_t expected_generation,
                                      uint64_t page_index) {
    if (!object || !object->pager || expected_generation == 0) return 0;
    PagerObject* pager = object->pager;
    VmObjectSpaceSet space_set = { 0 };
    if (vm_object_space_set_collect(object, &space_set) != NEVA_STATUS_OK) {
        return 0;
    }

    VmObjectResidentPage* evicted = NULL;
    uint64_t obj_irq = spinlock_acquire_irqsave(&object->lock);
    uint64_t pager_irq = spinlock_acquire_irqsave(&pager->lock);
    if (__atomic_load_n(&object->rmap_generation, __ATOMIC_ACQUIRE)
            == space_set.rmap_generation
        && object->pager == pager
        && object->generation == expected_generation
        && object->resident_pages > 0
        && pager->resident_pages > 0) {
        VmObjectResidentPage* page = vm_object_resident_find_locked(
            object, expected_generation, page_index);
        if (page && page->dirty_generation == 0
            && page->pending_dirty_generation == 0
            && page->writeback_generation == 0
            && pmm_frame_pincount(page->physical_address) == 0) {
            int busy = 0;
            for (PagerRequestRecord* req = pager->requests;
                 req; req = req->next) {
                if (req->object == object && req->page_index == page_index) {
                    busy = 1;
                    break;
                }
            }
            for (PagerWritebackRecord* wb = pager->writebacks;
                 !busy && wb; wb = wb->next) {
                if (wb->object == object && wb->page_index == page_index) {
                    busy = 1;
                    break;
                }
            }
            uint32_t mappings = 0U;
            NevaStatus status = busy ? NEVA_STATUS_BUSY : NEVA_STATUS_OK;
            for (uint32_t i = 0U;
                 status == NEVA_STATUS_OK && i < space_set.count; i++) {
                status = evict_space_single_page(
                    object, space_set.spaces[i], page_index,
                    page->physical_address, &mappings, 0);
            }
            if (status == NEVA_STATUS_OK
                && __atomic_load_n(&object->rmap_generation, __ATOMIC_ACQUIRE)
                       == space_set.rmap_generation
                && pmm_frame_refcount(page->physical_address)
                       == (uint64_t)1U + mappings
                && pmm_frame_pincount(page->physical_address) == 0) {
                for (uint32_t i = 0U;
                     status == NEVA_STATUS_OK && i < space_set.count; i++) {
                    status = evict_space_single_page(
                        object, space_set.spaces[i], page_index,
                        page->physical_address, &mappings, 1);
                }
                if (status == NEVA_STATUS_OK) {
                    vm_object_resident_unlink_locked(object, page);
                    object->resident_pages--;
                    pager->resident_pages--;
                    pager_object_record_evictions_locked(pager, 1);
                    evicted = page;
                }
            }
        }
    }
    spinlock_release(&pager->lock);
    spinlock_irq_restore(pager_irq);
    spinlock_release(&object->lock);
    spinlock_irq_restore(obj_irq);

    vm_object_space_set_release(&space_set);
    if (!evicted) return 0;
    (void)pmm_frame_release(evicted->physical_address);
    kfree(evicted);
    return 1;
}
