#include "vm_writeback.h"
#include "audit_metrics.h"

#include <stddef.h>

#include "event.h"
#include "frame_grant.h"
#include "pager_object.h"
#include "pager_request.h"
#include "pmm.h"
#include "service_runtime.h"
#include "thread.h"
#include "vm.h"
#include "vm_object.h"

extern void* kmalloc(size_t size);
extern void kfree(void* pointer);

typedef struct {
    NevaThread* thread;
    AddressSpace* address_space;
} WritebackSpace;

typedef struct {
    PagerObject* pager;
    uint64_t object_id;
    uint64_t page_index;
    uint64_t dirty_generation;
    uint64_t attempt_id;
} WritebackDelivery;

typedef struct WritebackBatch WritebackBatch;

typedef struct PagerWritebackBatchMember {
    WritebackBatch* batch;
    struct PagerWritebackBatchMember* next;
} PagerWritebackBatchMember;

struct WritebackBatch {
    SpinLock lock;
    NevaEvent* completion_event;
    VmObject* invalidate_object;
    uint64_t invalidate_first_page;
    uint64_t invalidate_page_count;
    uint64_t invalidate_generation;
    uint32_t pending;
    NevaStatus completion_status;
    uint8_t sealed;
    PagerWritebackBatchMember members[NEVA_MSYNC_MAX_PAGES];
};

typedef enum {
    WRITEBACK_BATCH_CLEAN = 0,
    WRITEBACK_BATCH_EXISTING = 1,
    WRITEBACK_BATCH_NEW = 2,
} WritebackBatchPageState;

typedef struct {
    uint64_t page_index;
    uintptr_t physical_address;
    uint64_t object_generation;
    uint64_t dirty_generation;
    PagerWritebackRecord* existing;
    PagerWritebackRecord* record;
    WritebackDelivery* delivery;
    WritebackBatchPageState state;
} WritebackBatchPage;

static NevaStatus writeback_invalidate_clean_range(
    VmObject* object, uint64_t first_page, uint64_t page_count,
    uint64_t expected_generation);

static WritebackBatch* writeback_batch_create(
        VmObject* invalidate_object, uint64_t first_page,
        uint64_t page_count, uint64_t generation) {
    WritebackBatch* batch = (WritebackBatch*)kmalloc(sizeof(*batch));
    if (!batch) return NULL;
    NevaEvent* event = event_create(0, 1);
    if (!event) {
        kfree(batch);
        return NULL;
    }
    spinlock_init(&batch->lock);
    batch->completion_event = (NevaEvent*)object_acquire(&event->base);
    batch->invalidate_object = invalidate_object
        ? (VmObject*)object_acquire(&invalidate_object->base) : NULL;
    batch->invalidate_first_page = first_page;
    batch->invalidate_page_count = page_count;
    batch->invalidate_generation = generation;
    batch->completion_status = NEVA_STATUS_OK;
    return batch;
}

static void writeback_batch_discard(WritebackBatch* batch) {
    if (!batch) return;
    object_release(batch->invalidate_object
        ? &batch->invalidate_object->base : NULL);
    object_release(&batch->completion_event->base);
    kfree(batch);
}

static void writeback_batch_complete(WritebackBatch* batch,
                                     NevaStatus terminal) {
    if (terminal == NEVA_STATUS_OK && batch->invalidate_object) {
        terminal = writeback_invalidate_clean_range(
            batch->invalidate_object, batch->invalidate_first_page,
            batch->invalidate_page_count, batch->invalidate_generation);
    }
    (void)event_complete(batch->completion_event, terminal);
    object_release(batch->invalidate_object
        ? &batch->invalidate_object->base : NULL);
    object_release(&batch->completion_event->base);
    kfree(batch);
}

static void writeback_batch_attach_locked(
        PagerWritebackRecord* record,
        PagerWritebackBatchMember* member,
        WritebackBatch* batch) {
    uint64_t irq_state = spinlock_acquire_irqsave(&batch->lock);
    batch->pending++;
    spinlock_release(&batch->lock);
    spinlock_irq_restore(irq_state);
    member->batch = batch;
    member->next = record->batch_waiters;
    record->batch_waiters = member;
}

static void writeback_batch_finish_member(
        PagerWritebackBatchMember* member, NevaStatus status) {
    if (!member || !member->batch) return;
    WritebackBatch* batch = member->batch;
    int complete = 0;
    NevaStatus terminal = NEVA_STATUS_OK;
    uint64_t irq_state = spinlock_acquire_irqsave(&batch->lock);
    if (status != NEVA_STATUS_OK) batch->completion_status = NEVA_STATUS_IO;
    if (batch->pending > 0) batch->pending--;
    if (batch->sealed && batch->pending == 0) {
        complete = 1;
        terminal = batch->completion_status;
    }
    spinlock_release(&batch->lock);
    spinlock_irq_restore(irq_state);
    if (complete) writeback_batch_complete(batch, terminal);
}

static void writeback_batch_finish_members(
        PagerWritebackBatchMember* members, NevaStatus status) {
    while (members) {
        PagerWritebackBatchMember* next = members->next;
        members->next = NULL;
        writeback_batch_finish_member(members, status);
        members = next;
    }
}

static NevaEvent* writeback_batch_seal(WritebackBatch* batch) {
    if (!batch) return NULL;
    NevaEvent* completion = (NevaEvent*)object_acquire(
        &batch->completion_event->base);
    int complete = 0;
    NevaStatus terminal = NEVA_STATUS_OK;
    uint64_t irq_state = spinlock_acquire_irqsave(&batch->lock);
    batch->sealed = 1;
    if (batch->pending == 0) {
        complete = 1;
        terminal = batch->completion_status;
    }
    spinlock_release(&batch->lock);
    spinlock_irq_restore(irq_state);
    if (complete) writeback_batch_complete(batch, terminal);
    return completion;
}

static void writeback_spaces_release(WritebackSpace* spaces,
                                     uint32_t count) {
    while (count > 0) {
        WritebackSpace* space = &spaces[--count];
        vm_address_unpin(&space->address_space->vm);
        scheduler_thread_release(space->thread);
    }
}

static NevaStatus writeback_spaces_collect(WritebackSpace* spaces,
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
        if (vm_address_pin(&address_space->vm) != NEVA_STATUS_OK) {
            scheduler_thread_release(thread);
            writeback_spaces_release(spaces, count);
            return NEVA_STATUS_BUSY;
        }
        spaces[count++] = (WritebackSpace){
            .thread = thread,
            .address_space = address_space,
        };
    }
    *count_out = count;
    return NEVA_STATUS_OK;
}

static VmObjectResidentPage* resident_find(
        VmObject* object, uint64_t object_generation,
        uint64_t page_index, uintptr_t physical_address) {
    VmObjectResidentPage* page = vm_object_resident_find_locked(
        object, object_generation, page_index);
    if (!page) return NULL;
    if (physical_address != 0 && page->physical_address != physical_address) {
        return NULL;
    }
    return page;
}

static void writeback_invalidate_counts_reset(VmObject* object) {
    for (VmObjectResidentPage* page = object->resident;
         page; page = page->next) {
        page->eviction_mappings = 0;
    }
}

static NevaStatus writeback_space_invalidate(
        AddressSpace* address_space, VmObject* object,
        uint64_t first_page, uint64_t end_page,
        uint64_t expected_generation, int commit) {
    uint64_t first_offset = first_page * USER_PAGE_SIZE;
    uint64_t end_offset = end_page * USER_PAGE_SIZE;
    uint64_t vm_irq_state = vm_address_lock(&address_space->vm);
    NevaStatus status = NEVA_STATUS_OK;
    for (const VmArea* area = address_space->vm.areas.head;
         area; area = area->next) {
        if (area->kind != VM_AREA_VM_OBJECT || area->object != object) {
            continue;
        }
        uint64_t area_length = area->end - area->start;
        if (area->backing_offset > UINT64_MAX - area_length) {
            status = NEVA_STATUS_BAD_STATE;
            break;
        }
        uint64_t area_end_offset = area->backing_offset + area_length;
        uint64_t overlap_start = area->backing_offset > first_offset
            ? area->backing_offset : first_offset;
        uint64_t overlap_end = area_end_offset < end_offset
            ? area_end_offset : end_offset;
        if (overlap_start >= overlap_end) continue;
        uintptr_t virtual_start = area->start
            + (uintptr_t)(overlap_start - area->backing_offset);
        uintptr_t virtual_end = area->start
            + (uintptr_t)(overlap_end - area->backing_offset);
        int unmapped = 0;
        for (uintptr_t virtual_page = virtual_start;
             virtual_page < virtual_end; virtual_page += USER_PAGE_SIZE) {
            uint64_t page_index = (area->backing_offset
                + (virtual_page - area->start)) / USER_PAGE_SIZE;
            if (page_index < first_page || page_index >= end_page) continue;
            uintptr_t physical = mmu_get_physical(
                address_space, virtual_page);
            if (physical == 0) continue;
            if (commit) {
                (void)mmu_unmap_page(address_space, virtual_page);
                unmapped = 1;
                continue;
            }
            VmObjectResidentPage* resident = resident_find(
                object, expected_generation, page_index, physical);
            if (!resident) {
                status = NEVA_STATUS_BAD_STATE;
                break;
            }
            if (resident->eviction_mappings == UINT32_MAX) {
                status = NEVA_STATUS_LIMIT_REACHED;
                break;
            }
            resident->eviction_mappings++;
        }
        if (commit && unmapped) {
            mmu_prune_empty_user_tables(
                address_space, virtual_start, virtual_end);
        }
        if (status != NEVA_STATUS_OK) break;
    }
    vm_address_unlock(&address_space->vm, vm_irq_state);
    return status;
}

static NevaStatus writeback_invalidate_clean_range(
        VmObject* object, uint64_t first_page, uint64_t page_count,
        uint64_t expected_generation) {
    if (!object || !object->pager || page_count == 0
        || first_page > UINT64_MAX - page_count) {
        return NEVA_STATUS_BUSY;
    }

    WritebackSpace* spaces = (WritebackSpace*)kmalloc(
        sizeof(WritebackSpace) * NEVA_MAX_THREADS);
    if (!spaces) return NEVA_STATUS_BUSY;
    uint32_t space_count = 0;
    NevaStatus status = writeback_spaces_collect(spaces, &space_count);
    if (status != NEVA_STATUS_OK) {
        kfree(spaces);
        return NEVA_STATUS_BUSY;
    }

    uint64_t end_page = first_page + page_count;
    VmObjectResidentPage* evicted = NULL;
    uint64_t evicted_pages = 0;
    uint64_t object_irq_state = spinlock_acquire_irqsave(&object->lock);
    uint64_t pager_irq_state = spinlock_acquire_irqsave(
        &object->pager->lock);
    if (expected_generation == 0
        || object->generation != expected_generation
        || object->pager_generation != object->pager->generation
        || end_page > object->size_bytes / USER_PAGE_SIZE) {
        status = NEVA_STATUS_BUSY;
    }
    if (status == NEVA_STATUS_OK) {
        for (PagerRequestRecord* request = object->pager->requests;
             request; request = request->next) {
            if (request->object == object
                && request->page_index >= first_page
                && request->page_index < end_page) {
                status = NEVA_STATUS_BUSY;
                break;
            }
        }
    }
    if (status == NEVA_STATUS_OK) {
        for (PagerWritebackRecord* record = object->pager->writebacks;
             record; record = record->next) {
            if (record->object == object
                && record->page_index >= first_page
                && record->page_index < end_page) {
                status = NEVA_STATUS_BUSY;
                break;
            }
        }
    }
    if (status == NEVA_STATUS_OK) {
        writeback_invalidate_counts_reset(object);
        for (uint32_t index = 0; index < space_count; index++) {
            status = writeback_space_invalidate(
                spaces[index].address_space, object, first_page, end_page,
                expected_generation, 0);
            if (status != NEVA_STATUS_OK) break;
        }
    }
    if (status == NEVA_STATUS_OK) {
        for (VmObjectResidentPage* page = object->resident;
             page; page = page->next) {
            if (page->object_generation != expected_generation
                || page->page_index < first_page
                || page->page_index >= end_page) {
                continue;
            }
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
        status = NEVA_STATUS_BUSY;
    }
    if (status == NEVA_STATUS_OK) {
        for (uint32_t index = 0; index < space_count; index++) {
            status = writeback_space_invalidate(
                spaces[index].address_space, object, first_page, end_page,
                expected_generation, 1);
            if (status != NEVA_STATUS_OK) break;
        }
    }
    if (status == NEVA_STATUS_OK) {
        VmObjectResidentPage* page = object->resident;
        while (page) {
            VmObjectResidentPage* next = page->next;
            page->eviction_mappings = 0;
            if (page->object_generation == expected_generation
                && page->page_index >= first_page
                && page->page_index < end_page) {
                vm_object_resident_unlink_locked(object, page);
                page->next = evicted;
                evicted = page;
            }
            page = next;
        }
        object->resident_pages -= evicted_pages;
        object->pager->resident_pages -= evicted_pages;
        pager_object_record_evictions_locked(object->pager, evicted_pages);
    } else {
        writeback_invalidate_counts_reset(object);
        status = NEVA_STATUS_BUSY;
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
    writeback_spaces_release(spaces, space_count);
    kfree(spaces);
    return status;
}

static NevaStatus writeback_space_protect(
        AddressSpace* address_space, VmObject* object,
        uint64_t page_index, uintptr_t physical_address, int commit) {
    uint64_t page_offset = page_index * USER_PAGE_SIZE;
    uint64_t vm_irq_state = vm_address_lock(&address_space->vm);
    NevaStatus status = NEVA_STATUS_OK;
    for (const VmArea* area = address_space->vm.areas.head;
         area; area = area->next) {
        if (area->kind != VM_AREA_VM_OBJECT || area->object != object
            || (area->map_flags & VM_MAP_SHARED) == 0
            || (area->prot & VM_PROT_WRITE) == 0) {
            continue;
        }
        uint64_t area_length = area->end - area->start;
        if (page_offset < area->backing_offset
            || page_offset - area->backing_offset >= area_length) {
            continue;
        }
        uintptr_t virtual_page = area->start
            + (uintptr_t)(page_offset - area->backing_offset);
        uintptr_t mapped = mmu_get_physical(address_space, virtual_page);
        if (mapped == 0) continue;
        if (mapped != physical_address) {
            status = NEVA_STATUS_BAD_STATE;
            break;
        }
        if (commit
            && mmu_remap_page(
                   address_space, virtual_page,
                   PTE_USER_VM_OBJECT_RO) < 0) {
            status = NEVA_STATUS_BAD_STATE;
            break;
        }
    }
    vm_address_unlock(&address_space->vm, vm_irq_state);
    return status;
}

static PagerWritebackRecord* writeback_find_locked(
        PagerObject* pager, uint64_t object_id, uint64_t page_index,
        uint64_t dirty_generation, uint64_t attempt_id) {
    for (PagerWritebackRecord* record = pager->writebacks;
         record; record = record->next) {
        if (record->object_id == object_id
            && record->page_index == page_index
            && record->dirty_generation == dirty_generation
            && (attempt_id == 0 || record->attempt_id == attempt_id)) {
            return record;
        }
    }
    return NULL;
}

static void writeback_detach_locked(PagerObject* pager,
                                    PagerWritebackRecord* record) {
    PagerWritebackRecord** link = &pager->writebacks;
    while (*link && *link != record) link = &(*link)->next;
    if (*link == record) {
        *link = record->next;
        record->next = NULL;
    }
}

static void writeback_record_release(PagerWritebackRecord* record) {
    if (!record) return;
    object_release(record->completion_event
        ? &record->completion_event->base : NULL);
    object_release(record->grant ? &record->grant->base : NULL);
    object_release(record->object ? &record->object->base : NULL);
    kfree(record);
}

static NevaStatus pager_writeback_complete_attempt(
        PagerObject* pager, uint64_t object_id, uint64_t page_index,
        uint64_t dirty_generation, uint64_t frame_id,
        NevaStatus status, NevaThread* mapped_thread,
        uint64_t attempt_id) {
    if (!pager || object_id == 0 || dirty_generation == 0
        || (frame_id == 0 && attempt_id == 0)
        || (status != NEVA_STATUS_OK && status != NEVA_STATUS_IO
            && status != NEVA_STATUS_PEER_CLOSED
            && status != NEVA_STATUS_PEER_RESTARTED
            && status != NEVA_STATUS_CANCELLED)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }

    VmObject* object = NULL;
    PagerWritebackBatchMember* batch_waiters = NULL;
    uint64_t pager_irq_state = spinlock_acquire_irqsave(&pager->lock);
    PagerWritebackRecord* snapshot = writeback_find_locked(
        pager, object_id, page_index, dirty_generation, attempt_id);
    if (snapshot) {
        object = (VmObject*)object_acquire(&snapshot->object->base);
    }
    spinlock_release(&pager->lock);
    spinlock_irq_restore(pager_irq_state);
    if (!object) return NEVA_STATUS_STALE;

    uint64_t object_irq_state = spinlock_acquire_irqsave(&object->lock);
    pager_irq_state = spinlock_acquire_irqsave(&pager->lock);
    PagerWritebackRecord* record = writeback_find_locked(
        pager, object_id, page_index, dirty_generation, attempt_id);
    NevaStatus result = NEVA_STATUS_OK;
    if (!record || record->object != object
        || (frame_id != 0 && record->grant->frame_id != frame_id)
        || record->state != PAGER_WRITEBACK_ACTIVE) {
        result = NEVA_STATUS_STALE;
    } else {
        record->state = PAGER_WRITEBACK_COMPLETING;
    }
    spinlock_release(&pager->lock);
    spinlock_irq_restore(pager_irq_state);
    spinlock_release(&object->lock);
    spinlock_irq_restore(object_irq_state);
    if (result != NEVA_STATUS_OK) {
        object_release(&object->base);
        return result;
    }

    NevaStatus revoke_status = frame_grant_revoke(
        record->grant, mapped_thread, NEVA_STATUS_STALE);
    if (revoke_status != NEVA_STATUS_OK
        && revoke_status != NEVA_STATUS_STALE) {
        object_irq_state = spinlock_acquire_irqsave(&object->lock);
        pager_irq_state = spinlock_acquire_irqsave(&pager->lock);
        if (writeback_find_locked(
                pager, object_id, page_index, dirty_generation,
                attempt_id) == record
            && record->state == PAGER_WRITEBACK_COMPLETING) {
            record->state = PAGER_WRITEBACK_ACTIVE;
        }
        spinlock_release(&pager->lock);
        spinlock_irq_restore(pager_irq_state);
        spinlock_release(&object->lock);
        spinlock_irq_restore(object_irq_state);
        object_release(&object->base);
        return revoke_status;
    }

    object_irq_state = spinlock_acquire_irqsave(&object->lock);
    pager_irq_state = spinlock_acquire_irqsave(&pager->lock);
    record = writeback_find_locked(
        pager, object_id, page_index, dirty_generation, attempt_id);
    VmObjectResidentPage* resident = resident_find(
        object, object->generation, page_index, 0);
    if (!record || record->object != object
        || record->state != PAGER_WRITEBACK_COMPLETING
        || !resident
        || resident->writeback_generation != dirty_generation) {
        result = NEVA_STATUS_STALE;
    } else {
        resident->writeback_generation = 0;
        if (status == NEVA_STATUS_OK) {
            if (resident->dirty_generation == 0) {
                resident->dirty_error = NEVA_STATUS_OK;
                if (object->dirty_pages == 0) {
                    result = NEVA_STATUS_BAD_STATE;
                } else {
                    object->dirty_pages--;
                }
            }
        } else {
            if (resident->dirty_generation == 0) {
                resident->dirty_generation = dirty_generation;
            }
            resident->dirty_error = NEVA_STATUS_IO;
        }
        if (result == NEVA_STATUS_OK) {
            writeback_detach_locked(pager, record);
            batch_waiters = record->batch_waiters;
            record->batch_waiters = NULL;
        }
    }
    spinlock_release(&pager->lock);
    spinlock_irq_restore(pager_irq_state);
    spinlock_release(&object->lock);
    spinlock_irq_restore(object_irq_state);
    object_release(&object->base);
    if (result == NEVA_STATUS_OK) {
        audit_metric_add(
            status == NEVA_STATUS_OK
                ? AUDIT_METRIC_PAGER_WRITEBACK_COMPLETED
                : AUDIT_METRIC_PAGER_WRITEBACK_FAILED,
            1);
        (void)event_complete(
            record->completion_event,
            status == NEVA_STATUS_OK ? NEVA_STATUS_OK : NEVA_STATUS_IO);
        writeback_batch_finish_members(
            batch_waiters,
            status == NEVA_STATUS_OK ? NEVA_STATUS_OK : NEVA_STATUS_IO);
        writeback_record_release(record);
    }
    return result;
}

NevaStatus pager_writeback_complete(
        PagerObject* pager, uint64_t object_id, uint64_t page_index,
        uint64_t dirty_generation, uint64_t frame_id, NevaStatus status,
        NevaThread* mapped_thread) {
    return pager_writeback_complete_attempt(
        pager, object_id, page_index, dirty_generation, frame_id, status,
        mapped_thread, 0);
}

static void writeback_delivery_complete(void* opaque, NevaStatus status,
                                        NevaThread* server) {
    WritebackDelivery* delivery = (WritebackDelivery*)opaque;
    if (!delivery) return;
    // A service reply is not durability evidence. If the provider did not
    // mark this exact generation clean before replying, restore it as dirty.
    NevaStatus terminal = status == NEVA_STATUS_PEER_CLOSED
            || status == NEVA_STATUS_PEER_RESTARTED
        ? NEVA_STATUS_PEER_CLOSED : NEVA_STATUS_IO;
    (void)pager_writeback_complete_attempt(
        delivery->pager, delivery->object_id, delivery->page_index,
        delivery->dirty_generation, 0, terminal, server,
        delivery->attempt_id);
    object_release(&delivery->pager->base);
    kfree(delivery);
}

static NevaStatus vm_writeback_start(
        NevaThread* caller, uintptr_t address, uint64_t length,
        int join_existing, int fail_on_dirty_error,
        NevaEvent** completion_out) {
    if (!caller || !caller->address_space || length != USER_PAGE_SIZE
        || (address & (USER_PAGE_SIZE - 1U)) != 0
        || (completion_out && *completion_out)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }

    AddressSpace* caller_as = caller->address_space;
    NevaStatus status = vm_address_pin(&caller_as->vm);
    if (status != NEVA_STATUS_OK) return status;
    VmAreaBacking* backing = NULL;
    VmObject* object = NULL;
    uint64_t page_index = 0;
    uint64_t vm_irq_state = vm_address_lock(&caller_as->vm);
    const VmArea* area = vm_area_find(&caller_as->vm.areas, address);
    if (!area || area->kind != VM_AREA_VM_OBJECT
        || (area->map_flags & VM_MAP_SHARED) == 0
        || (area->prot & VM_PROT_WRITE) == 0
        || address > area->end - USER_PAGE_SIZE) {
        status = NEVA_STATUS_INVALID_ARGUMENT;
    } else {
        backing = (VmAreaBacking*)area->accounting;
        status = vm_area_backing_acquire(backing);
        if (status == NEVA_STATUS_OK) {
            object = (VmObject*)area->object;
            uint64_t delta = address - area->start;
            if (delta > UINT64_MAX - area->backing_offset) {
                status = NEVA_STATUS_OVERFLOW;
            } else {
                page_index = (area->backing_offset + delta)
                    / USER_PAGE_SIZE;
            }
        }
    }
    vm_address_unlock(&caller_as->vm, vm_irq_state);
    vm_address_unpin(&caller_as->vm);
    if (status != NEVA_STATUS_OK) {
        vm_area_backing_release(backing);
        return status;
    }

    uintptr_t physical_address = 0;
    uint64_t object_generation = 0;
    uint64_t dirty_generation = 0;
retry_snapshot:
    physical_address = 0;
    object_generation = 0;
    dirty_generation = 0;
    uint64_t object_irq_state = spinlock_acquire_irqsave(&object->lock);
    VmObjectResidentPage* resident = resident_find(
        object, object->generation, page_index, 0);
    if (!resident || resident->dirty_generation == 0) {
        if (resident && resident->writeback_generation != 0) {
            if (!join_existing || !completion_out) {
                status = NEVA_STATUS_BUSY;
            } else {
                uint64_t pager_irq_state = spinlock_acquire_irqsave(
                    &object->pager->lock);
                PagerWritebackRecord* existing = writeback_find_locked(
                    object->pager, object->object_id, page_index,
                    resident->writeback_generation, 0);
                if (existing && existing->completion_event) {
                    *completion_out = (NevaEvent*)object_acquire(
                        &existing->completion_event->base);
                    status = NEVA_STATUS_OK;
                } else {
                    status = NEVA_STATUS_STALE;
                }
                spinlock_release(&object->pager->lock);
                spinlock_irq_restore(pager_irq_state);
            }
        } else {
            status = NEVA_STATUS_OK;
        }
    } else if (resident->pending_dirty_generation != 0
               || resident->writeback_generation != 0) {
        status = NEVA_STATUS_BUSY;
    } else if (fail_on_dirty_error
               && resident->dirty_error == NEVA_STATUS_IO) {
        status = NEVA_STATUS_IO;
    } else {
        physical_address = resident->physical_address;
        object_generation = object->generation;
        dirty_generation = resident->dirty_generation;
        status = NEVA_STATUS_OK;
    }
    spinlock_release(&object->lock);
    spinlock_irq_restore(object_irq_state);
    if (status != NEVA_STATUS_OK || dirty_generation == 0) goto out;

    WritebackSpace* spaces = (WritebackSpace*)kmalloc(
        sizeof(WritebackSpace) * NEVA_MAX_THREADS);
    if (!spaces) {
        status = NEVA_STATUS_NO_MEMORY;
        goto out;
    }
    uint32_t space_count = 0;
    status = writeback_spaces_collect(spaces, &space_count);
    if (status != NEVA_STATUS_OK) {
        kfree(spaces);
        goto out;
    }

    PagerWritebackRecord* record = (PagerWritebackRecord*)kmalloc(
        sizeof(*record));
    WritebackDelivery* delivery = (WritebackDelivery*)kmalloc(
        sizeof(*delivery));
    NevaEvent* completion = event_create(0, 1);
    if (!record || !delivery || !completion) {
        kfree(record);
        kfree(delivery);
        if (completion) completion->base.vtable->destroy(&completion->base);
        status = NEVA_STATUS_NO_MEMORY;
        goto release_spaces;
    }
    record->object = (VmObject*)object_acquire(&object->base);
    FrameGrant* grant = frame_grant_create_resident(
        object->pager, object, dirty_generation, object_generation,
        page_index, physical_address, &status);
    if (!grant) {
        object_release(&record->object->base);
        kfree(record);
        kfree(delivery);
        completion->base.vtable->destroy(&completion->base);
        goto release_spaces;
    }
    record->completion_event = (NevaEvent*)object_acquire(&completion->base);
    record->grant = (FrameGrant*)object_acquire(&grant->base);
    record->object_id = object->object_id;
    record->object_generation = object_generation;
    record->page_index = page_index;
    record->dirty_generation = dirty_generation;
    record->state = PAGER_WRITEBACK_ACTIVE;

    PagerObject* pager = object->pager;
    object_irq_state = spinlock_acquire_irqsave(&object->lock);
    uint64_t pager_irq_state = spinlock_acquire_irqsave(&pager->lock);
    resident = resident_find(
        object, object_generation, page_index, physical_address);
    if (!resident || resident->dirty_generation != dirty_generation
        || resident->pending_dirty_generation != 0
        || resident->writeback_generation != 0
        || writeback_find_locked(
               pager, object->object_id, page_index, dirty_generation, 0)) {
        status = NEVA_STATUS_STALE;
    } else if (pager->next_writeback_id == 0) {
        status = NEVA_STATUS_LIMIT_REACHED;
    }
    for (uint32_t index = 0;
         status == NEVA_STATUS_OK && index < space_count; index++) {
        status = writeback_space_protect(
            spaces[index].address_space, object, page_index,
            physical_address, 0);
    }
    for (uint32_t index = 0;
         status == NEVA_STATUS_OK && index < space_count; index++) {
        status = writeback_space_protect(
            spaces[index].address_space, object, page_index,
            physical_address, 1);
    }
    if (status == NEVA_STATUS_OK) {
        record->attempt_id = pager->next_writeback_id++;
        resident->writeback_generation = dirty_generation;
        resident->dirty_generation = 0;
        record->next = pager->writebacks;
        pager->writebacks = record;
        audit_metric_add(AUDIT_METRIC_PAGER_WRITEBACK_STARTED, 1);
    }
    spinlock_release(&pager->lock);
    spinlock_irq_restore(pager_irq_state);
    spinlock_release(&object->lock);
    spinlock_irq_restore(object_irq_state);
    if (status != NEVA_STATUS_OK) {
        writeback_record_release(record);
        kfree(delivery);
        if (join_existing && status == NEVA_STATUS_STALE) {
            writeback_spaces_release(spaces, space_count);
            kfree(spaces);
            goto retry_snapshot;
        }
        goto release_spaces;
    }

    if (completion_out) {
        *completion_out = (NevaEvent*)object_acquire(
            &record->completion_event->base);
    }

    *delivery = (WritebackDelivery){
        .pager = (PagerObject*)object_acquire(&pager->base),
        .object_id = object->object_id,
        .page_index = page_index,
        .dirty_generation = dirty_generation,
        .attempt_id = record->attempt_id,
    };
    NevaPagerFaultV1 notification = {
        .magic = NEVA_PAGER_FAULT_MAGIC,
        .version = NEVA_PAGER_ABI_VERSION,
        .size = sizeof(notification),
        .request = PAGER_REQUEST_WRITEBACK,
        .access = PAGER_ACCESS_WRITE,
        .fault_cookie = dirty_generation,
        .pager_id = pager->pager_id,
        .pager_generation = pager->generation,
        .object_id = object->object_id,
        .object_generation = object_generation,
        .page_index = page_index,
    };
    status = service_port_enqueue_pager_fault(
        pager->service_port, pager->service_port_generation,
        &notification, &grant->base,
        writeback_delivery_complete, delivery);
    if (status != NEVA_STATUS_OK) {
        object_release(&delivery->pager->base);
        kfree(delivery);
        (void)pager_writeback_complete_attempt(
            pager, object->object_id, page_index, dirty_generation,
            0, NEVA_STATUS_IO, NULL, record->attempt_id);
    }

release_spaces:
    writeback_spaces_release(spaces, space_count);
    kfree(spaces);
out:
    vm_area_backing_release(backing);
    vm_area_backing_reap_deferred();
    return status;
}

static void writeback_batch_pages_release(
        WritebackBatchPage* pages, uint32_t page_count) {
    if (!pages) return;
    for (uint32_t index = 0; index < page_count; index++) {
        WritebackBatchPage* page = &pages[index];
        if (page->record) writeback_record_release(page->record);
        kfree(page->delivery);
        page->record = NULL;
        page->delivery = NULL;
    }
}

static NevaStatus vm_writeback_start_batch(
        NevaThread* caller, uintptr_t address, uint64_t length,
        int invalidate, int fail_on_dirty_error,
        NevaEvent** completion_out) {
    if (!caller || !caller->address_space || !completion_out
        || *completion_out || length == 0
        || (address & (USER_PAGE_SIZE - 1U)) != 0
        || (length & (USER_PAGE_SIZE - 1U)) != 0
        || length / USER_PAGE_SIZE > NEVA_MSYNC_MAX_PAGES
        || address > UINTPTR_MAX - length) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }

    uint32_t page_count = (uint32_t)(length / USER_PAGE_SIZE);
    AddressSpace* caller_as = caller->address_space;
    NevaStatus status = vm_address_pin(&caller_as->vm);
    if (status != NEVA_STATUS_OK) return status;
    VmAreaBacking* backing = NULL;
    VmObject* object = NULL;
    uint64_t first_page_index = 0;
    uint64_t vm_irq_state = vm_address_lock(&caller_as->vm);
    const VmArea* area = vm_area_find(&caller_as->vm.areas, address);
    if (!area || area->kind != VM_AREA_VM_OBJECT
        || (area->map_flags & VM_MAP_SHARED) == 0
        || (area->prot & VM_PROT_WRITE) == 0
        || length > area->end - address) {
        status = NEVA_STATUS_INVALID_ARGUMENT;
    } else {
        backing = (VmAreaBacking*)area->accounting;
        status = vm_area_backing_acquire(backing);
        if (status == NEVA_STATUS_OK) {
            object = (VmObject*)area->object;
            uint64_t delta = address - area->start;
            if (!object || !object->pager
                || delta > UINT64_MAX - area->backing_offset
                || area->backing_offset + delta
                       > UINT64_MAX - length
                || area->backing_offset + delta + length
                       > object->size_bytes) {
                status = NEVA_STATUS_INVALID_ARGUMENT;
            } else {
                first_page_index = (area->backing_offset + delta)
                    / USER_PAGE_SIZE;
            }
        }
    }
    vm_address_unlock(&caller_as->vm, vm_irq_state);
    vm_address_unpin(&caller_as->vm);
    if (status != NEVA_STATUS_OK) {
        vm_area_backing_release(backing);
        return status;
    }

    WritebackBatchPage pages[NEVA_MSYNC_MAX_PAGES] = { 0 };
    PagerObject* pager = object->pager;
    uint32_t active_pages = 0;
    uint64_t object_irq_state = spinlock_acquire_irqsave(&object->lock);
    uint64_t pager_irq_state = spinlock_acquire_irqsave(&pager->lock);
    uint64_t object_generation = object->generation;
    for (uint32_t index = 0; index < page_count; index++) {
        WritebackBatchPage* page = &pages[index];
        page->page_index = first_page_index + index;
        VmObjectResidentPage* resident = resident_find(
            object, object->generation, page->page_index, 0);
        if (!resident || resident->dirty_generation == 0) {
            if (resident && resident->writeback_generation != 0) {
                page->existing = writeback_find_locked(
                    pager, object->object_id, page->page_index,
                    resident->writeback_generation, 0);
                if (!page->existing
                    || page->existing->state != PAGER_WRITEBACK_ACTIVE) {
                    status = NEVA_STATUS_STALE;
                    break;
                }
                page->state = WRITEBACK_BATCH_EXISTING;
                active_pages++;
            }
            continue;
        }
        if (resident->pending_dirty_generation != 0
            || resident->writeback_generation != 0) {
            status = NEVA_STATUS_BUSY;
            break;
        }
        if (fail_on_dirty_error
            && resident->dirty_error == NEVA_STATUS_IO) {
            status = NEVA_STATUS_IO;
            break;
        }
        page->physical_address = resident->physical_address;
        page->object_generation = object->generation;
        page->dirty_generation = resident->dirty_generation;
        page->state = WRITEBACK_BATCH_NEW;
        active_pages++;
    }
    spinlock_release(&pager->lock);
    spinlock_irq_restore(pager_irq_state);
    spinlock_release(&object->lock);
    spinlock_irq_restore(object_irq_state);
    if (status != NEVA_STATUS_OK) goto out;
    if (active_pages == 0) {
        status = invalidate ? writeback_invalidate_clean_range(
            object, first_page_index, page_count, object_generation)
            : NEVA_STATUS_OK;
        goto out;
    }

    WritebackBatch* batch = writeback_batch_create(
        invalidate ? object : NULL, first_page_index, page_count,
        object_generation);
    if (!batch) {
        status = NEVA_STATUS_NO_MEMORY;
        goto out;
    }
    for (uint32_t index = 0; index < page_count; index++) {
        WritebackBatchPage* page = &pages[index];
        if (page->state != WRITEBACK_BATCH_NEW) continue;
        page->record = (PagerWritebackRecord*)kmalloc(
            sizeof(*page->record));
        page->delivery = (WritebackDelivery*)kmalloc(
            sizeof(*page->delivery));
        NevaEvent* completion = event_create(0, 1);
        if (!page->record || !page->delivery || !completion) {
            if (completion) {
                completion->base.vtable->destroy(&completion->base);
            }
            status = NEVA_STATUS_NO_MEMORY;
            goto release_batch;
        }
        page->record->object = (VmObject*)object_acquire(&object->base);
        FrameGrant* grant = frame_grant_create_resident(
            pager, object, page->dirty_generation,
            page->object_generation, page->page_index,
            page->physical_address, &status);
        if (!grant) goto release_batch;
        page->record->completion_event = (NevaEvent*)object_acquire(
            &completion->base);
        page->record->grant = (FrameGrant*)object_acquire(&grant->base);
        page->record->object_id = object->object_id;
        page->record->object_generation = page->object_generation;
        page->record->page_index = page->page_index;
        page->record->dirty_generation = page->dirty_generation;
        page->record->state = PAGER_WRITEBACK_ACTIVE;
    }

    WritebackSpace* spaces = (WritebackSpace*)kmalloc(
        sizeof(WritebackSpace) * NEVA_MAX_THREADS);
    if (!spaces) {
        status = NEVA_STATUS_NO_MEMORY;
        goto release_batch;
    }
    uint32_t space_count = 0;
    status = writeback_spaces_collect(spaces, &space_count);
    if (status != NEVA_STATUS_OK) {
        kfree(spaces);
        goto release_batch;
    }

    object_irq_state = spinlock_acquire_irqsave(&object->lock);
    pager_irq_state = spinlock_acquire_irqsave(&pager->lock);
    uint32_t new_pages = 0;
    for (uint32_t index = 0; index < page_count; index++) {
        WritebackBatchPage* page = &pages[index];
        VmObjectResidentPage* resident = resident_find(
            object, object->generation, page->page_index, 0);
        if (page->state == WRITEBACK_BATCH_CLEAN) {
            if (resident && (resident->dirty_generation != 0
                             || resident->writeback_generation != 0
                             || resident->pending_dirty_generation != 0)) {
                status = NEVA_STATUS_STALE;
            }
        } else if (page->state == WRITEBACK_BATCH_EXISTING) {
            if (!resident || resident->dirty_generation != 0
                || resident->writeback_generation == 0
                || writeback_find_locked(
                       pager, object->object_id, page->page_index,
                       resident->writeback_generation, 0)
                       != page->existing
                || page->existing->state != PAGER_WRITEBACK_ACTIVE) {
                status = NEVA_STATUS_STALE;
            }
        } else if (!resident
                   || resident->physical_address != page->physical_address
                   || object->generation != page->object_generation
                   || resident->dirty_generation != page->dirty_generation
                   || resident->pending_dirty_generation != 0
                   || resident->writeback_generation != 0
                   || writeback_find_locked(
                          pager, object->object_id, page->page_index,
                          page->dirty_generation, 0)) {
            status = NEVA_STATUS_STALE;
        } else {
            new_pages++;
        }
        if (status != NEVA_STATUS_OK) break;
    }
    if (status == NEVA_STATUS_OK && new_pages != 0
        && (pager->next_writeback_id == 0
            || new_pages - 1U > UINT64_MAX - pager->next_writeback_id)) {
        status = NEVA_STATUS_LIMIT_REACHED;
    }
    for (uint32_t index = 0;
         status == NEVA_STATUS_OK && index < page_count; index++) {
        WritebackBatchPage* page = &pages[index];
        if (page->state != WRITEBACK_BATCH_NEW) continue;
        for (uint32_t space = 0;
             status == NEVA_STATUS_OK && space < space_count; space++) {
            status = writeback_space_protect(
                spaces[space].address_space, object, page->page_index,
                page->physical_address, 0);
        }
    }
    for (uint32_t index = 0;
         status == NEVA_STATUS_OK && index < page_count; index++) {
        WritebackBatchPage* page = &pages[index];
        if (page->state != WRITEBACK_BATCH_NEW) continue;
        for (uint32_t space = 0;
             status == NEVA_STATUS_OK && space < space_count; space++) {
            status = writeback_space_protect(
                spaces[space].address_space, object, page->page_index,
                page->physical_address, 1);
        }
    }
    if (status == NEVA_STATUS_OK) {
        for (uint32_t index = 0; index < page_count; index++) {
            WritebackBatchPage* page = &pages[index];
            PagerWritebackRecord* record = page->state
                    == WRITEBACK_BATCH_EXISTING
                ? page->existing : page->record;
            if (page->state == WRITEBACK_BATCH_NEW) {
                VmObjectResidentPage* resident = resident_find(
                    object, page->object_generation, page->page_index,
                    page->physical_address);
                record->attempt_id = pager->next_writeback_id++;
                resident->writeback_generation = page->dirty_generation;
                resident->dirty_generation = 0;
                record->next = pager->writebacks;
                pager->writebacks = record;
            }
            if (page->state != WRITEBACK_BATCH_CLEAN) {
                writeback_batch_attach_locked(
                    record, &batch->members[index], batch);
            }
        }
        audit_metric_add(AUDIT_METRIC_PAGER_WRITEBACK_STARTED, new_pages);
    }
    spinlock_release(&pager->lock);
    spinlock_irq_restore(pager_irq_state);
    spinlock_release(&object->lock);
    spinlock_irq_restore(object_irq_state);
    if (status != NEVA_STATUS_OK) {
        writeback_spaces_release(spaces, space_count);
        kfree(spaces);
        goto release_batch;
    }

    for (uint32_t index = 0; index < page_count; index++) {
        WritebackBatchPage* page = &pages[index];
        if (page->state != WRITEBACK_BATCH_NEW) continue;
        uint64_t attempt_id = page->record->attempt_id;
        FrameGrant* grant = page->record->grant;
        *page->delivery = (WritebackDelivery){
            .pager = (PagerObject*)object_acquire(&pager->base),
            .object_id = object->object_id,
            .page_index = page->page_index,
            .dirty_generation = page->dirty_generation,
            .attempt_id = attempt_id,
        };
        NevaPagerFaultV1 notification = {
            .magic = NEVA_PAGER_FAULT_MAGIC,
            .version = NEVA_PAGER_ABI_VERSION,
            .size = sizeof(notification),
            .request = PAGER_REQUEST_WRITEBACK,
            .access = PAGER_ACCESS_WRITE,
            .fault_cookie = page->dirty_generation,
            .pager_id = pager->pager_id,
            .pager_generation = pager->generation,
            .object_id = object->object_id,
            .object_generation = page->object_generation,
            .page_index = page->page_index,
        };
        NevaStatus enqueue = service_port_enqueue_pager_fault(
            pager->service_port, pager->service_port_generation,
            &notification, &grant->base,
            writeback_delivery_complete, page->delivery);
        if (enqueue != NEVA_STATUS_OK) {
            object_release(&page->delivery->pager->base);
            kfree(page->delivery);
            (void)pager_writeback_complete_attempt(
                pager, object->object_id, page->page_index,
                page->dirty_generation, 0, NEVA_STATUS_IO, NULL,
                attempt_id);
        }
        page->record = NULL;
        page->delivery = NULL;
    }
    writeback_spaces_release(spaces, space_count);
    kfree(spaces);
    *completion_out = writeback_batch_seal(batch);
    status = NEVA_STATUS_OK;
    goto out;

release_batch:
    writeback_batch_pages_release(pages, page_count);
    writeback_batch_discard(batch);
out:
    vm_area_backing_release(backing);
    vm_area_backing_reap_deferred();
    return status;
}

NevaStatus vm_writeback_async(NevaThread* caller,
                              uintptr_t address, uint64_t length,
                              uint32_t flags, uint64_t deadline_ns) {
    if (flags != NEVA_MSYNC_ASYNC || deadline_ns != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (length == USER_PAGE_SIZE) {
        return vm_writeback_start(
            caller, address, length, 0, 0, NULL);
    }
    NevaEvent* completion = NULL;
    NevaStatus status = vm_writeback_start_batch(
        caller, address, length, 0, 0, &completion);
    object_release(completion ? &completion->base : NULL);
    return status;
}

NevaStatus vm_writeback_sync(
        NevaThread* caller, uintptr_t address, uint64_t length,
        uint32_t flags, uint64_t deadline_ns, TrapFrame* frame,
        int* blocked_out) {
    if (!frame || !blocked_out
        || (flags != 0 && flags != NEVA_MSYNC_INVALIDATE)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    *blocked_out = 0;
    NevaEvent* completion = NULL;
    NevaStatus status = length == USER_PAGE_SIZE
            && flags == 0
        ? vm_writeback_start(
              caller, address, length, 1, 1, &completion)
        : vm_writeback_start_batch(
              caller, address, length,
              (flags & NEVA_MSYNC_INVALIDATE) != 0, 1, &completion);
    if (!completion) return status;
    int blocked = 0;
    status = event_wait(
        completion, caller, deadline_ns, 0, frame, &blocked);
    object_release(&completion->base);
    *blocked_out = blocked;
    return status;
}
