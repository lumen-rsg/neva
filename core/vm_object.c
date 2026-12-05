#include "vm_object.h"

#include <stddef.h>

#include "handle.h"
#include "pager_object.h"
#include "pager_request.h"
#include "physical_access.h"
#include "pmm.h"
#include "user_access.h"
#include "vm.h"
#ifndef NEVA_HOST_TEST
#include "audit_metrics.h"
#endif

extern void* kmalloc(size_t size);
extern void kfree(void* pointer);

static SpinLock g_vm_object_identity_lock = { 0 };
static uint64_t g_next_vm_object_id = 1;

static void vm_object_destroy(NevaObject* base) {
    VmObject* object = (VmObject*)base;
    VmObjectResidentPage* page = object->resident;
    while (page) {
        VmObjectResidentPage* next = page->next;
        (void)pmm_frame_release(page->physical_address);
        kfree(page);
        page = next;
    }
    if (object->pager && object->resident_pages != 0) {
        uint64_t irq_state = spinlock_acquire_irqsave(&object->pager->lock);
        if (object->pager->resident_pages >= object->resident_pages) {
            object->pager->resident_pages -= object->resident_pages;
        } else {
            object->pager->resident_pages = 0;
        }
        spinlock_release(&object->pager->lock);
        spinlock_irq_restore(irq_state);
    }
    object_release(object->pager ? &object->pager->base : NULL);
    kfree(object);
}

static void vm_object_mapping_backing_destroy(VmAreaBacking* backing) {
    if (!backing) return;
    object_release((NevaObject*)backing->object);
    kfree(backing);
}

VmAreaBacking* vm_object_mapping_backing_create_owned(VmObject* object) {
    if (!object) return NULL;
    VmAreaBacking* backing = (VmAreaBacking*)kmalloc(sizeof(VmAreaBacking));
    if (!backing) return NULL;
    backing->object = object;
    backing->destroy = vm_object_mapping_backing_destroy;
    spinlock_init(&backing->lock);
    backing->references = 0;
    backing->terminal = 0;
    backing->deferred_next = NULL;
    return backing;
}

NevaStatus vm_object_validate_pager_create(
        const NevaPagerVmObjectCreateV1* request) {
    if (!request || request->magic != NEVA_PAGER_VMO_CREATE_MAGIC
        || request->version != NEVA_PAGER_ABI_VERSION
        || request->size != sizeof(*request)
        || request->reserved0 != 0 || request->reserved1 != 0
        || (request->flags
            & ~(VM_OBJECT_FLAG_RESIZABLE | VM_OBJECT_FLAG_EXECUTABLE)) != 0
        || request->stable_filesystem_id == 0
        || request->stable_object_id == 0
        || request->object_generation == 0
        || request->expected_pager_generation == 0
        || request->size_bytes == 0
        || request->size_bytes > NEVA_VMO_MAX_SIZE
        || (request->size_bytes & (USER_PAGE_SIZE - 1U)) != 0
        || (request->pager_offset & (USER_PAGE_SIZE - 1U)) != 0
        || request->pager_offset > UINT64_MAX - request->size_bytes) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint32_t protection = request->max_prot;
    if ((protection & ~VM_PROT_MASK) != 0
        || (protection & VM_PROT_READ) == 0
        || ((protection & VM_PROT_WRITE) != 0
            && (protection & VM_PROT_READ) == 0)
        || ((protection & VM_PROT_EXEC) != 0
            && (protection & VM_PROT_READ) == 0)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if ((protection & (VM_PROT_WRITE | VM_PROT_EXEC))
            == (VM_PROT_WRITE | VM_PROT_EXEC)
        || ((request->flags & VM_OBJECT_FLAG_EXECUTABLE) != 0)
            != ((protection & VM_PROT_EXEC) != 0)) {
        return NEVA_STATUS_ACCESS_DENIED;
    }
    return NEVA_STATUS_OK;
}

void vm_object_get_info(const VmObject* object, NevaVmObjectInfoV1* info) {
    if (!object || !info) return;
    uint64_t irq_state = spinlock_acquire_irqsave(
        (SpinLock*)&object->lock);
    *info = (NevaVmObjectInfoV1){
        .magic = NEVA_VM_OBJECT_INFO_MAGIC,
        .version = NEVA_PAGER_ABI_VERSION,
        .size = sizeof(*info),
        .flags = object->flags,
        .max_prot = object->max_prot,
        .object_id = object->object_id,
        .generation = object->generation,
        .size_bytes = object->size_bytes,
        .resident_pages = object->resident_pages,
        .pager_id = object->pager_id,
        .dirty_pages = object->dirty_pages,
    };
    spinlock_release((SpinLock*)&object->lock);
    spinlock_irq_restore(irq_state);
}

NevaStatus vm_object_resident_acquire(VmObject* object, uint64_t page_index,
                                      uintptr_t* physical_address_out,
                                      uint64_t* generation_out) {
    if (!object || !physical_address_out || *physical_address_out != 0
        || !generation_out || *generation_out != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint64_t irq_state = spinlock_acquire_irqsave(&object->lock);
    NevaStatus status = NEVA_STATUS_NOT_FOUND;
    for (VmObjectResidentPage* page = object->resident;
         page; page = page->next) {
        if (page->object_generation != object->generation
            || page->page_index != page_index) {
            continue;
        }
        status = pmm_frame_acquire(page->physical_address) == 0
            ? NEVA_STATUS_OK : NEVA_STATUS_BAD_STATE;
        if (status == NEVA_STATUS_OK) {
            *physical_address_out = page->physical_address;
            *generation_out = object->generation;
        }
        break;
    }
    spinlock_release(&object->lock);
    spinlock_irq_restore(irq_state);
    return status;
}

NevaStatus vm_object_resident_commit_owned(VmObject* object,
                                           VmObjectResidentPage* page) {
    if (!object || !object->pager || !page
        || page->physical_address == 0
        || page->object_generation == 0
        || page->page_index >= object->size_bytes / USER_PAGE_SIZE
        || page->next) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint64_t object_irq_state = spinlock_acquire_irqsave(&object->lock);
    uint64_t pager_irq_state = spinlock_acquire_irqsave(
        &object->pager->lock);
    NevaStatus status = NEVA_STATUS_OK;
    if (page->object_generation != object->generation
        || object->pager_generation != object->pager->generation) {
        status = NEVA_STATUS_STALE;
    } else if (object->resident_pages == UINT64_MAX
               || object->pager->resident_pages
                      >= object->pager->cache_limit_pages) {
        status = NEVA_STATUS_QUOTA_EXCEEDED;
#ifndef NEVA_HOST_TEST
        audit_metric_add(AUDIT_METRIC_QUOTA_REJECT, 1);
#endif
    } else {
        for (VmObjectResidentPage* existing = object->resident;
             existing; existing = existing->next) {
            if (existing->object_generation == page->object_generation
                && existing->page_index == page->page_index) {
                status = NEVA_STATUS_ALREADY_EXISTS;
                break;
            }
        }
    }
    if (status == NEVA_STATUS_OK) {
        page->next = object->resident;
        object->resident = page;
        object->resident_pages++;
        object->pager->resident_pages++;
    }
    spinlock_release(&object->pager->lock);
    spinlock_irq_restore(pager_irq_state);
    spinlock_release(&object->lock);
    spinlock_irq_restore(object_irq_state);
    return status;
}

NevaStatus vm_object_invalidate_clean(VmObject* object, uint64_t offset,
                                      uint64_t length,
                                      uint64_t expected_generation,
                                      uint64_t* evicted_pages_out) {
    if (!object || !object->pager || !evicted_pages_out
        || *evicted_pages_out != 0 || length == 0
        || (offset & (USER_PAGE_SIZE - 1U)) != 0
        || (length & (USER_PAGE_SIZE - 1U)) != 0
        || offset > UINT64_MAX - length) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint64_t end = offset + length;
    uint64_t first_page = offset / USER_PAGE_SIZE;
    uint64_t end_page = end / USER_PAGE_SIZE;
    uint64_t object_irq_state = spinlock_acquire_irqsave(&object->lock);
    uint64_t pager_irq_state = spinlock_acquire_irqsave(
        &object->pager->lock);
    NevaStatus status = NEVA_STATUS_OK;
    if (expected_generation == 0
        || expected_generation != object->generation) {
        status = NEVA_STATUS_STALE;
    } else if (end > object->size_bytes) {
        status = NEVA_STATUS_INVALID_ARGUMENT;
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
    uint64_t evicted_pages = 0;
    if (status == NEVA_STATUS_OK) {
        for (VmObjectResidentPage* page = object->resident;
             page; page = page->next) {
            if (page->object_generation != expected_generation
                || page->page_index < first_page
                || page->page_index >= end_page) {
                continue;
            }
            if (page->dirty_generation != 0
                || page->pending_dirty_generation != 0
                || page->writeback_generation != 0
                || pmm_frame_refcount(page->physical_address) != 1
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

    VmObjectResidentPage* evicted = NULL;
    if (status == NEVA_STATUS_OK) {
        VmObjectResidentPage** link = &object->resident;
        while (*link) {
            VmObjectResidentPage* page = *link;
            if (page->object_generation == expected_generation
                && page->page_index >= first_page
                && page->page_index < end_page) {
                *link = page->next;
                page->next = evicted;
                evicted = page;
            } else {
                link = &page->next;
            }
        }
        object->resident_pages -= evicted_pages;
        object->pager->resident_pages -= evicted_pages;
        pager_object_record_evictions_locked(object->pager, evicted_pages);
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
    if (status == NEVA_STATUS_OK) *evicted_pages_out = evicted_pages;
    return status;
}

static uint64_t vm_object_rpc(NevaObject* base, const NevaMessage* message) {
    if (!base || !message || !message->caller) {
        return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (message->method == VM_OBJECT_RPC_RESIZE) {
        if (message->arg1 != 0 || message->arg2 != 0) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        return (uint64_t)(int64_t)vm_object_resize_anonymous(
            (VmObject*)base, message->arg0);
    }
    if (message->method != VM_OBJECT_RPC_QUERY) {
        return (uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED;
    }
    if (message->arg1 != sizeof(NevaVmObjectInfoV1) || message->arg2 != 0) {
        return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaVmObjectInfoV1 info;
    vm_object_get_info((const VmObject*)base, &info);
    return copy_to_rpc(message, (uintptr_t)message->arg0,
                       &info, sizeof(info)) == 0
        ? NEVA_STATUS_OK : (uint64_t)(int64_t)NEVA_STATUS_FAULT;
}

#ifndef NEVA_HOST_TEST
NevaStatus vm_object_anonymous_resident_get_or_alloc(
        VmObject* object, uint64_t page_index,
        uintptr_t* physical_address_out, uint64_t* generation_out) {
    if (!object || !physical_address_out || *physical_address_out != 0
        || !generation_out || *generation_out != 0
        || (object->flags & VM_OBJECT_FLAG_ANONYMOUS) == 0
        || object->pager != NULL) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint64_t irq_state = spinlock_acquire_irqsave(&object->lock);
    if (page_index >= object->size_bytes / USER_PAGE_SIZE) {
        spinlock_release(&object->lock);
        spinlock_irq_restore(irq_state);
        return NEVA_STATUS_NOT_FOUND;
    }
    for (VmObjectResidentPage* page = object->resident;
         page; page = page->next) {
        if (page->object_generation == object->generation
            && page->page_index == page_index) {
            NevaStatus status = pmm_frame_acquire(page->physical_address) == 0
                ? NEVA_STATUS_OK : NEVA_STATUS_BAD_STATE;
            if (status == NEVA_STATUS_OK) {
                *physical_address_out = page->physical_address;
                *generation_out = object->generation;
            }
            spinlock_release(&object->lock);
            spinlock_irq_restore(irq_state);
            return status;
        }
    }
    spinlock_release(&object->lock);
    spinlock_irq_restore(irq_state);

    uintptr_t physical = pmm_alloc_page();
    if (physical == 0) return NEVA_STATUS_NO_MEMORY;
#ifndef NEVA_HOST_TEST
    uint64_t* words = physical_to_kernel(physical);
    for (size_t i = 0; i < USER_PAGE_SIZE / sizeof(uint64_t); i++) {
        words[i] = 0;
    }
#endif
    VmObjectResidentPage* node =
        (VmObjectResidentPage*)kmalloc(sizeof(VmObjectResidentPage));
    if (!node) {
        (void)pmm_frame_release(physical);
        return NEVA_STATUS_NO_MEMORY;
    }

    irq_state = spinlock_acquire_irqsave(&object->lock);
    if (page_index >= object->size_bytes / USER_PAGE_SIZE) {
        spinlock_release(&object->lock);
        spinlock_irq_restore(irq_state);
        kfree(node);
        (void)pmm_frame_release(physical);
        return NEVA_STATUS_NOT_FOUND;
    }
    for (VmObjectResidentPage* existing = object->resident;
         existing; existing = existing->next) {
        if (existing->object_generation == object->generation
            && existing->page_index == page_index) {
            NevaStatus status = pmm_frame_acquire(existing->physical_address) == 0
                ? NEVA_STATUS_OK : NEVA_STATUS_BAD_STATE;
            if (status == NEVA_STATUS_OK) {
                *physical_address_out = existing->physical_address;
                *generation_out = object->generation;
            }
            spinlock_release(&object->lock);
            spinlock_irq_restore(irq_state);
            kfree(node);
            (void)pmm_frame_release(physical);
            return status;
        }
    }
    if (pmm_frame_acquire(physical) != 0) {
        spinlock_release(&object->lock);
        spinlock_irq_restore(irq_state);
        kfree(node);
        (void)pmm_frame_release(physical);
        return NEVA_STATUS_BAD_STATE;
    }
    *node = (VmObjectResidentPage){
        .physical_address = physical,
        .object_generation = object->generation,
        .page_index = page_index,
        .next = object->resident,
    };
    object->resident = node;
    object->resident_pages++;
    *physical_address_out = physical;
    *generation_out = object->generation;
    spinlock_release(&object->lock);
    spinlock_irq_restore(irq_state);
    return NEVA_STATUS_OK;
}
#endif

NevaStatus vm_object_resize_anonymous(VmObject* object, uint64_t new_size) {
    if (!object
        || (object->flags & (VM_OBJECT_FLAG_ANONYMOUS | VM_OBJECT_FLAG_RESIZABLE))
               != (VM_OBJECT_FLAG_ANONYMOUS | VM_OBJECT_FLAG_RESIZABLE)
        || object->pager != NULL
        || new_size < USER_PAGE_SIZE || new_size > NEVA_VMO_MAX_SIZE
        || (new_size & (USER_PAGE_SIZE - 1U)) != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }

    uint64_t irq_state = spinlock_acquire_irqsave(&object->lock);
    if (new_size >= object->size_bytes) {
        object->size_bytes = new_size;
        spinlock_release(&object->lock);
        spinlock_irq_restore(irq_state);
        return NEVA_STATUS_OK;
    }

    uint64_t keep_pages = new_size / USER_PAGE_SIZE;
    for (const VmObjectResidentPage* page = object->resident;
         page; page = page->next) {
        if (page->page_index >= keep_pages
            && (pmm_frame_refcount(page->physical_address) != 1
                || pmm_frame_pincount(page->physical_address) != 0)) {
            spinlock_release(&object->lock);
            spinlock_irq_restore(irq_state);
            return NEVA_STATUS_BUSY;
        }
    }

    VmObjectResidentPage* dropped = NULL;
    VmObjectResidentPage** link = &object->resident;
    uint64_t dropped_count = 0;
    while (*link) {
        VmObjectResidentPage* page = *link;
        if (page->page_index >= keep_pages) {
            *link = page->next;
            page->next = dropped;
            dropped = page;
            dropped_count++;
        } else {
            link = &page->next;
        }
    }
    object->size_bytes = new_size;
    if (object->resident_pages >= dropped_count) {
        object->resident_pages -= dropped_count;
    } else {
        object->resident_pages = 0;
    }
    spinlock_release(&object->lock);
    spinlock_irq_restore(irq_state);

    while (dropped) {
        VmObjectResidentPage* next = dropped->next;
        (void)pmm_frame_release(dropped->physical_address);
        kfree(dropped);
        dropped = next;
    }
    return NEVA_STATUS_OK;
}

static const INevaObjectVTable vm_object_vtable = {
    .destroy = vm_object_destroy,
    .get_type = NULL,
    .rpc = vm_object_rpc,
};

NevaStatus vm_object_validate_anonymous(uint64_t size_bytes,
                                        VmProt max_prot, uint32_t flags) {
    if (size_bytes == 0 || size_bytes > NEVA_VMO_MAX_SIZE
        || (size_bytes & (USER_PAGE_SIZE - 1)) != 0
        || (flags & ~VM_OBJECT_FLAG_RESIZABLE) != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint32_t protection = (uint32_t)max_prot;
    if ((protection & ~VM_PROT_MASK) != 0
        || (protection & VM_PROT_READ) == 0
        || (protection & VM_PROT_EXEC) != 0
        || ((protection & VM_PROT_WRITE) != 0
            && (protection & VM_PROT_READ) == 0)) {
        return (protection & VM_PROT_EXEC) != 0
            ? NEVA_STATUS_ACCESS_DENIED : NEVA_STATUS_INVALID_ARGUMENT;
    }
    return NEVA_STATUS_OK;
}

VmObject* vm_object_create_anonymous(uint64_t size_bytes,
                                     VmProt max_prot, uint32_t flags) {
    if (vm_object_validate_anonymous(size_bytes, max_prot, flags)
        != NEVA_STATUS_OK) {
        return NULL;
    }
    VmObject* object = (VmObject*)kmalloc(sizeof(VmObject));
    if (!object) return NULL;

    uint64_t irq_state = spinlock_acquire_irqsave(&g_vm_object_identity_lock);
    uint64_t object_id = g_next_vm_object_id;
    if (g_next_vm_object_id != 0) g_next_vm_object_id++;
    spinlock_release(&g_vm_object_identity_lock);
    spinlock_irq_restore(irq_state);
    if (object_id == 0) {
        kfree(object);
        return NULL;
    }

    object_init_typed(&object->base, &vm_object_vtable,
                      NEVA_OBJECT_VM_OBJECT);
    object->object_id = object_id;
    object->generation = 1;
    object->size_bytes = size_bytes;
    object->next_dirty_generation = 1;
    object->pager = NULL;
    object->max_prot = max_prot;
    object->flags = VM_OBJECT_FLAG_ANONYMOUS | flags;
    return object;
}

VmObject* vm_object_create_pager(
        PagerObject* pager, const NevaPagerVmObjectCreateV1* request,
        NevaStatus* status_out) {
    NevaStatus status = vm_object_validate_pager_create(request);
    if (status != NEVA_STATUS_OK || !pager) {
        if (status_out) {
            *status_out = pager ? status : NEVA_STATUS_INVALID_ARGUMENT;
        }
        return NULL;
    }
    VmObject* object = (VmObject*)kmalloc(sizeof(VmObject));
    if (!object) {
        if (status_out) *status_out = NEVA_STATUS_NO_MEMORY;
        return NULL;
    }
    PagerObject* retained = (PagerObject*)object_acquire(&pager->base);
    uint64_t pager_irq_state = spinlock_acquire_irqsave(&pager->lock);
    uint64_t pager_id = pager->pager_id;
    if (pager->generation != request->expected_pager_generation) {
        status = NEVA_STATUS_STALE;
    }
    spinlock_release(&pager->lock);
    spinlock_irq_restore(pager_irq_state);
    if (status != NEVA_STATUS_OK) {
        object_release(&retained->base);
        kfree(object);
        if (status_out) *status_out = status;
        return NULL;
    }

    uint64_t identity_irq_state = spinlock_acquire_irqsave(
        &g_vm_object_identity_lock);
    uint64_t object_id = g_next_vm_object_id;
    if (g_next_vm_object_id != 0) g_next_vm_object_id++;
    spinlock_release(&g_vm_object_identity_lock);
    spinlock_irq_restore(identity_irq_state);
    if (object_id == 0) {
        object_release(&retained->base);
        kfree(object);
        if (status_out) *status_out = NEVA_STATUS_LIMIT_REACHED;
        return NULL;
    }

    object_init_typed(&object->base, &vm_object_vtable,
                      NEVA_OBJECT_VM_OBJECT);
    object->object_id = object_id;
    object->generation = 1;
    object->size_bytes = request->size_bytes;
    object->next_dirty_generation = 1;
    object->pager_id = pager_id;
    object->pager_generation = request->expected_pager_generation;
    object->stable_filesystem_id = request->stable_filesystem_id;
    object->stable_object_id = request->stable_object_id;
    object->backing_generation = request->object_generation;
    object->pager_offset = request->pager_offset;
    object->pager = retained;
    object->max_prot = (VmProt)request->max_prot;
    object->flags = VM_OBJECT_FLAG_PAGER_BACKED | request->flags;
    if (status_out) *status_out = NEVA_STATUS_OK;
    return object;
}
