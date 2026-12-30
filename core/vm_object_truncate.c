#include "vm_object.h"

#include <stddef.h>

#include "frame_grant.h"
#include "mmu.h"
#include "pager_object.h"
#include "pager_request.h"
#include "pmm.h"
#include "thread.h"
#include "vm.h"

extern void* kmalloc(size_t size);
extern void kfree(void* pointer);

typedef struct {
    NevaThread* thread;
    AddressSpace* address_space;
} VmObjectTruncateSpace;

static void truncate_spaces_release(VmObjectTruncateSpace* spaces,
                                    uint32_t count) {
    while (count > 0) {
        VmObjectTruncateSpace* space = &spaces[--count];
        vm_address_unpin(&space->address_space->vm);
        scheduler_thread_release(space->thread);
    }
}

static NevaStatus truncate_spaces_collect(VmObjectTruncateSpace* spaces,
                                          uint32_t* count_out) {
    if (!spaces || !count_out || *count_out != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint32_t count = 0;
    for (int index = 0; index < NEVA_MAX_THREADS; index++) {
        NevaThread* thread = scheduler_get_thread(index);
        if (!thread) continue;
        AddressSpace* address_space = thread->address_space;
        if (!address_space) {
            scheduler_thread_release(thread);
            continue;
        }
        int duplicate = 0;
        for (uint32_t existing = 0; existing < count; existing++) {
            if (spaces[existing].address_space == address_space) {
                duplicate = 1;
                break;
            }
        }
        if (duplicate) {
            scheduler_thread_release(thread);
            continue;
        }
        NevaStatus status = vm_address_pin(&address_space->vm);
        if (status != NEVA_STATUS_OK) {
            scheduler_thread_release(thread);
            truncate_spaces_release(spaces, count);
            return NEVA_STATUS_BUSY;
        }
        spaces[count++] = (VmObjectTruncateSpace){
            .thread = thread,
            .address_space = address_space,
        };
    }
    *count_out = count;
    return NEVA_STATUS_OK;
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
            uintptr_t physical = mmu_get_physical(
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

    VmObjectTruncateSpace* spaces = (VmObjectTruncateSpace*)kmalloc(
        sizeof(VmObjectTruncateSpace) * NEVA_MAX_THREADS);
    if (!spaces) return NEVA_STATUS_NO_MEMORY;
    uint32_t space_count = 0;
    NevaStatus status = truncate_spaces_collect(spaces, &space_count);
    if (status != NEVA_STATUS_OK) {
        kfree(spaces);
        return status;
    }

    PagerRequestRecord* cancelled[PAGER_REQUEST_MAX_IN_FLIGHT] = { 0 };
    uint32_t cancelled_count = 0;
    VmObjectResidentPage* evicted = NULL;
    uint64_t evicted_pages = 0;
    uint64_t object_irq_state = spinlock_acquire_irqsave(&object->lock);
    uint64_t pager_irq_state = spinlock_acquire_irqsave(
        &object->pager->lock);
    uint64_t old_size = object->size_bytes;
    uint64_t new_generation = object->generation + 1U;
    uint64_t new_page_count = new_size / USER_PAGE_SIZE;

    if (expected_generation == 0
        || expected_generation != object->generation
        || object->pager_generation != object->pager->generation) {
        status = NEVA_STATUS_STALE;
    } else if ((object->flags & VM_OBJECT_FLAG_RESIZABLE) == 0
               || (object->seals & VM_OBJECT_SEAL_SHRINK) != 0) {
        status = NEVA_STATUS_ACCESS_DENIED;
    } else if (object->generation == UINT64_MAX) {
        status = NEVA_STATUS_LIMIT_REACHED;
    } else if (new_size >= old_size || offset != new_size
               || length != old_size - new_size) {
        status = NEVA_STATUS_INVALID_ARGUMENT;
    }

    if (status == NEVA_STATUS_OK) {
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

    if (status == NEVA_STATUS_OK) {
        truncate_mapping_counts_reset(object);
        for (uint32_t index = 0; index < space_count; index++) {
            status = truncate_space_suffix(
                object, spaces[index].address_space,
                expected_generation, new_size, 0);
            if (status != NEVA_STATUS_OK) break;
        }
    }

    if (status == NEVA_STATUS_OK) {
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
    if (status == NEVA_STATUS_OK
        && (object->resident_pages < evicted_pages
            || object->pager->resident_pages < evicted_pages)) {
        status = NEVA_STATUS_BAD_STATE;
    }

    if (status == NEVA_STATUS_OK) {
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

        for (uint32_t index = 0; index < space_count; index++) {
            status = truncate_space_suffix(
                object, spaces[index].address_space,
                expected_generation, new_size, 1);
            if (status != NEVA_STATUS_OK) break;
        }
    }

    if (status == NEVA_STATUS_OK) {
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
    truncate_spaces_release(spaces, space_count);
    kfree(spaces);
    return status;
}
