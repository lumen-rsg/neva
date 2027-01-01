#include "vm_object.h"

#include <stddef.h>

#include "frame_grant.h"
#include "handle.h"
#include "pager_object.h"
#include "pager_request.h"
#include "physical_access.h"
#include "pmm.h"
#include "thread.h"
#include "user_access.h"
#include "vm.h"
#include "vm_writeback.h"
#ifndef NEVA_HOST_TEST
#include "audit_metrics.h"
#include "mmu.h"
#endif

extern void* kmalloc(size_t size);
extern void kfree(void* pointer);

static struct {
    _Alignas(64) uint64_t next_id;
#if __GCC_ATOMIC_LLONG_LOCK_FREE < 2
    SpinLock lock;
#endif
} g_vm_object_identity = { .next_id = 1 };

static uint64_t allocate_vm_object_id(void) {
#if __GCC_ATOMIC_LLONG_LOCK_FREE >= 2
    uint64_t id = __atomic_load_n(&g_vm_object_identity.next_id, __ATOMIC_RELAXED);
    while (id != 0) {
        if (__atomic_compare_exchange_n(&g_vm_object_identity.next_id, &id, id + 1U,
                                        1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            return id;
        }
    }
    return 0;
#else
    uint64_t irq = spinlock_acquire_irqsave(&g_vm_object_identity.lock);
    uint64_t id = g_vm_object_identity.next_id;
    if (g_vm_object_identity.next_id != 0) g_vm_object_identity.next_id++;
    spinlock_release(&g_vm_object_identity.lock);
    spinlock_irq_restore(irq);
    return id;
#endif
}

#ifndef NEVA_HOST_TEST
static struct {
    _Alignas(64) uint64_t resident_pages;
#if __GCC_ATOMIC_LLONG_LOCK_FREE < 2
    SpinLock lock;
#endif
} g_anon_vmo_quota = { 0 };

static uint64_t anon_vmo_global_limit_pages(void) {
    uint64_t total = (uint64_t)pmm_total_count();
    uint64_t half = total / 2ULL;
    return half < 1024ULL ? 1024ULL : half;
}

static int anon_vmo_resident_try_reserve(void) {
    uint64_t limit = anon_vmo_global_limit_pages();
#if __GCC_ATOMIC_LLONG_LOCK_FREE >= 2
    uint64_t cur = __atomic_load_n(&g_anon_vmo_quota.resident_pages, __ATOMIC_RELAXED);
    while (cur < limit) {
        if (__atomic_compare_exchange_n(&g_anon_vmo_quota.resident_pages, &cur,
                                        cur + 1U, 1, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            return 1;
        }
    }
    return 0;
#else
    uint64_t irq = spinlock_acquire_irqsave(&g_anon_vmo_quota.lock);
    int ok = 0;
    if (g_anon_vmo_quota.resident_pages < limit) {
        g_anon_vmo_quota.resident_pages++;
        ok = 1;
    }
    spinlock_release(&g_anon_vmo_quota.lock);
    spinlock_irq_restore(irq);
    return ok;
#endif
}

static void anon_vmo_resident_release(uint64_t pages) {
    if (pages == 0) return;
#if __GCC_ATOMIC_LLONG_LOCK_FREE >= 2
    uint64_t cur = __atomic_load_n(&g_anon_vmo_quota.resident_pages, __ATOMIC_RELAXED);
    for (;;) {
        uint64_t next = cur >= pages ? cur - pages : 0U;
        if (__atomic_compare_exchange_n(&g_anon_vmo_quota.resident_pages, &cur,
                                        next, 1, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            return;
        }
    }
#else
    uint64_t irq = spinlock_acquire_irqsave(&g_anon_vmo_quota.lock);
    g_anon_vmo_quota.resident_pages =
        g_anon_vmo_quota.resident_pages >= pages
            ? g_anon_vmo_quota.resident_pages - pages : 0U;
    spinlock_release(&g_anon_vmo_quota.lock);
    spinlock_irq_restore(irq);
#endif
}
#endif

static void pager_lru_link_locked(PagerObject* pager, VmObject* object,
                                  VmObjectResidentPage* page) {
    if (!pager || !page) return;
    page->owner_object = object;
    page->lru_prev = NULL;
    page->lru_next = pager->lru_head;
    if (pager->lru_head) pager->lru_head->lru_prev = page;
    else pager->lru_tail = page;
    pager->lru_head = page;
}

static void pager_lru_unlink_locked(PagerObject* pager,
                                    VmObjectResidentPage* page) {
    if (!pager || !page) return;
    if (page->lru_prev) page->lru_prev->lru_next = page->lru_next;
    else if (pager->lru_head == page) pager->lru_head = page->lru_next;
    if (page->lru_next) page->lru_next->lru_prev = page->lru_prev;
    else if (pager->lru_tail == page) pager->lru_tail = page->lru_prev;
    page->lru_prev = NULL;
    page->lru_next = NULL;
    page->owner_object = NULL;
}

static inline size_t vm_object_resident_hash(uint64_t page_index,
                                               uint32_t mask) {
    uint64_t hash = page_index ^ (page_index >> 11);
    return (size_t)(hash & mask);
}

static void vm_object_ensure_buckets_locked(VmObject* object) {
    if (object->resident_buckets) return;
    for (size_t i = 0; i < VM_OBJECT_INLINE_BUCKETS; i++) {
        object->resident_inline_buckets[i] = NULL;
    }
    object->resident_buckets = object->resident_inline_buckets;
    object->resident_bucket_mask = VM_OBJECT_INLINE_BUCKETS - 1U;
}

VmObjectResidentPage* vm_object_resident_find_locked(
        const VmObject* object, uint64_t generation, uint64_t page_index) {
    if (!object || !object->resident) return NULL;
    VmObjectResidentPage* const* buckets = object->resident_buckets
        ? object->resident_buckets : object->resident_inline_buckets;
    uint32_t mask = object->resident_buckets
        ? object->resident_bucket_mask : (VM_OBJECT_INLINE_BUCKETS - 1U);
    size_t bucket = vm_object_resident_hash(page_index, mask);
    for (VmObjectResidentPage* page = buckets[bucket];
         page; page = page->hash_next) {
        if (page->page_index == page_index
            && (generation == 0 || page->object_generation == generation)) {
            return page;
        }
    }
    return NULL;
}

void vm_object_resident_insert_locked(VmObject* object,
                                      VmObjectResidentPage* page) {
    vm_object_ensure_buckets_locked(object);
    page->prev = NULL;
    page->next = object->resident;
    if (object->resident) object->resident->prev = page;
    object->resident = page;

    size_t bucket = vm_object_resident_hash(
        page->page_index, object->resident_bucket_mask);
    page->hash_next = object->resident_buckets[bucket];
    object->resident_buckets[bucket] = page;
    if (object->pager) {
        pager_lru_link_locked(object->pager, object, page);
    }
}

void vm_object_resident_unlink_locked(VmObject* object,
                                      VmObjectResidentPage* page) {
    if (object->pager) {
        pager_lru_unlink_locked(object->pager, page);
    }
    if (page->prev) page->prev->next = page->next;
    else object->resident = page->next;
    if (page->next) page->next->prev = page->prev;

    if (object->resident_buckets) {
        size_t bucket = vm_object_resident_hash(
            page->page_index, object->resident_bucket_mask);
        VmObjectResidentPage** hash_link = &object->resident_buckets[bucket];
        while (*hash_link) {
            if (*hash_link == page) {
                *hash_link = page->hash_next;
                break;
            }
            hash_link = &(*hash_link)->hash_next;
        }
    }
    page->prev = NULL;
    page->next = NULL;
    page->hash_next = NULL;
}

static void vm_object_maybe_grow_buckets(VmObject* object) {
    if (!object || object->resident_pages < 16U
        || (object->resident_buckets != NULL
            && object->resident_buckets != object->resident_inline_buckets)) {
        return;
    }

    VmObjectResidentPage** table = NULL;
#ifndef NEVA_HOST_TEST
    uintptr_t physical = pmm_alloc_page();
    if (physical == 0) return;
    table = (VmObjectResidentPage**)physical_to_kernel(physical);
#else
    table = (VmObjectResidentPage**)kmalloc(
        VM_OBJECT_DYNAMIC_BUCKETS * sizeof(VmObjectResidentPage*));
    if (!table) return;
#endif
    for (size_t i = 0; i < VM_OBJECT_DYNAMIC_BUCKETS; i++) {
        table[i] = NULL;
    }

    uint64_t irq_state = spinlock_acquire_irqsave(&object->lock);
    if (object->resident_buckets == NULL
        || object->resident_buckets == object->resident_inline_buckets) {
        uint32_t new_mask = (uint32_t)(VM_OBJECT_DYNAMIC_BUCKETS - 1U);
        for (VmObjectResidentPage* page = object->resident;
             page; page = page->next) {
            size_t bucket = vm_object_resident_hash(
                page->page_index, new_mask);
            page->hash_next = table[bucket];
            table[bucket] = page;
        }
        for (size_t i = 0; i < VM_OBJECT_INLINE_BUCKETS; i++) {
            object->resident_inline_buckets[i] = NULL;
        }
        object->resident_buckets = table;
        object->resident_bucket_mask = new_mask;
        table = NULL;
#ifndef NEVA_HOST_TEST
        physical = 0;
#endif
    }
    spinlock_release(&object->lock);
    spinlock_irq_restore(irq_state);

    if (table) {
#ifndef NEVA_HOST_TEST
        (void)pmm_frame_release(physical);
#else
        kfree(table);
#endif
    }
}

static void vm_object_destroy(NevaObject* base) {
    VmObject* object = (VmObject*)base;
    if (object->pager) {
        uint64_t irq_state = spinlock_acquire_irqsave(&object->pager->lock);
        for (VmObjectResidentPage* p = object->resident; p; p = p->next) {
            pager_lru_unlink_locked(object->pager, p);
        }
        if (object->resident_pages != 0) {
            if (object->pager->resident_pages >= object->resident_pages) {
                object->pager->resident_pages -= object->resident_pages;
            } else {
                object->pager->resident_pages = 0;
            }
        }
        spinlock_release(&object->pager->lock);
        spinlock_irq_restore(irq_state);
    }
#ifndef NEVA_HOST_TEST
    if ((object->flags & VM_OBJECT_FLAG_ANONYMOUS) != 0
        && object->resident_pages != 0) {
        anon_vmo_resident_release(object->resident_pages);
    }
#endif
    VmObjectResidentPage* page = object->resident;
    while (page) {
        VmObjectResidentPage* next = page->next;
        (void)pmm_frame_release(page->physical_address);
        kfree(page);
        page = next;
    }
    if (object->resident_buckets != NULL
        && object->resident_buckets != object->resident_inline_buckets) {
#ifndef NEVA_HOST_TEST
        (void)pmm_frame_release(kernel_to_physical(object->resident_buckets));
#else
        kfree(object->resident_buckets);
#endif
    }
    object_release(object->pager ? &object->pager->base : NULL);
    object_release(object->device_owner);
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
    uint32_t reported_flags = object->flags;
    if ((object->seals & VM_OBJECT_SEAL_SEAL) != 0) {
        reported_flags |= VM_OBJECT_FLAG_SEAL_SEAL;
    }
    if ((object->seals & VM_OBJECT_SEAL_SHRINK) != 0) {
        reported_flags |= VM_OBJECT_FLAG_SEAL_SHRINK;
    }
    if ((object->seals & VM_OBJECT_SEAL_GROW) != 0) {
        reported_flags |= VM_OBJECT_FLAG_SEAL_GROW;
    }
    if ((object->seals & VM_OBJECT_SEAL_WRITE) != 0) {
        reported_flags |= VM_OBJECT_FLAG_SEAL_WRITE;
    }
    if (object->revoked) {
        reported_flags |= VM_OBJECT_FLAG_REVOKED;
    }
    *info = (NevaVmObjectInfoV1){
        .magic = NEVA_VM_OBJECT_INFO_MAGIC,
        .version = NEVA_PAGER_ABI_VERSION,
        .size = sizeof(*info),
        .flags = reported_flags,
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
    VmObjectResidentPage* page = vm_object_resident_find_locked(
        object, object->generation, page_index);
    if (page) {
        status = pmm_frame_acquire(page->physical_address) == 0
            ? NEVA_STATUS_OK : NEVA_STATUS_BAD_STATE;
        if (status == NEVA_STATUS_OK) {
            *physical_address_out = page->physical_address;
            *generation_out = object->generation;
        }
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
        || page->next || page->prev || page->hash_next) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    vm_object_maybe_grow_buckets(object);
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
    } else if (vm_object_resident_find_locked(
                   object, page->object_generation, page->page_index)
               != NULL) {
        status = NEVA_STATUS_ALREADY_EXISTS;
    }
    if (status == NEVA_STATUS_OK) {
        vm_object_resident_insert_locked(object, page);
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
        VmObjectResidentPage* page = object->resident;
        while (page) {
            VmObjectResidentPage* next = page->next;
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

NevaStatus vm_object_validate_prefill(const NevaVmObjectPrefillV1* request) {
    if (!request || request->magic != NEVA_VM_OBJECT_PREFILL_MAGIC
        || request->version != NEVA_PAGER_ABI_VERSION
        || request->size != sizeof(*request) || request->flags != 0
        || request->pager_handle == NEVA_INVALID_HANDLE
        || request->expected_generation == 0
        || request->byte_length == 0
        || request->byte_length
               > (uint64_t)NEVA_VM_OBJECT_PREFILL_MAX_PAGES * USER_PAGE_SIZE
        || request->user_buffer == 0
        || request->user_buffer > UINT64_MAX - request->byte_length) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    return NEVA_STATUS_OK;
}

#ifndef NEVA_HOST_TEST
static uint64_t vm_object_rpc_prefill(VmObject* object,
                                      const NevaMessage* message) {
    if (message->arg1 != sizeof(NevaVmObjectPrefillV1)
        || message->arg2 != 0) {
        return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaVmObjectPrefillV1 req;
    if (copy_from_rpc(message, &req, (uintptr_t)message->arg0,
                      sizeof(req)) < 0) {
        return (uint64_t)(int64_t)NEVA_STATUS_FAULT;
    }
    NevaStatus status = vm_object_validate_prefill(&req);
    if (status != NEVA_STATUS_OK) {
        return (uint64_t)(int64_t)status;
    }
    if ((object->flags & VM_OBJECT_FLAG_PAGER_BACKED) == 0
        || object->pager == NULL) {
        return (uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED;
    }
    PagerObject* caller_pager = (PagerObject*)process_handle_acquire_typed(
        message->caller, req.pager_handle, HANDLE_RIGHT_ADMIN,
        NEVA_OBJECT_PAGER, NULL);
    if (!caller_pager || caller_pager != object->pager) {
        object_release(caller_pager ? &caller_pager->base : NULL);
        return (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
    }

    uint64_t page_count = (req.byte_length + USER_PAGE_SIZE - 1U)
        / USER_PAGE_SIZE;
    uint64_t object_irq_state = spinlock_acquire_irqsave(&object->lock);
    uint64_t pager_irq_state = spinlock_acquire_irqsave(&caller_pager->lock);
    uint64_t total_pages = object->size_bytes / USER_PAGE_SIZE;
    if (req.expected_generation != object->generation
        || object->pager_generation != caller_pager->generation) {
        status = NEVA_STATUS_STALE;
    } else if (req.start_page_index >= total_pages
               || page_count > total_pages - req.start_page_index
               || (req.byte_length < page_count * USER_PAGE_SIZE
                   && req.start_page_index + page_count != total_pages)) {
        status = NEVA_STATUS_INVALID_ARGUMENT;
    }
    spinlock_release(&caller_pager->lock);
    spinlock_irq_restore(pager_irq_state);
    spinlock_release(&object->lock);
    spinlock_irq_restore(object_irq_state);
    if (status != NEVA_STATUS_OK) {
        object_release(&caller_pager->base);
        return (uint64_t)(int64_t)status;
    }

    for (uint64_t i = 0; i < page_count; i++) {
        uint64_t page_index = req.start_page_index + i;
        int skip = 0;
        int stop = 0;
        object_irq_state = spinlock_acquire_irqsave(&object->lock);
        pager_irq_state = spinlock_acquire_irqsave(&caller_pager->lock);
        if (object->generation != req.expected_generation
            || object->pager_generation != caller_pager->generation
            || caller_pager->resident_pages
                   >= caller_pager->cache_limit_pages) {
            stop = 1;
        } else if (vm_object_resident_find_locked(
                       object, req.expected_generation, page_index) != NULL) {
            skip = 1;
        } else {
            for (PagerRequestRecord* r = caller_pager->requests;
                 r; r = r->next) {
                if (r->state != PAGER_REQUEST_STATE_TERMINAL
                    && r->object_id == object->object_id
                    && r->object_generation == req.expected_generation
                    && r->page_index == page_index) {
                    skip = 1;
                    break;
                }
            }
        }
        spinlock_release(&caller_pager->lock);
        spinlock_irq_restore(pager_irq_state);
        spinlock_release(&object->lock);
        spinlock_irq_restore(object_irq_state);
        if (stop) break;
        if (skip) continue;

        VmObjectResidentPage* node = (VmObjectResidentPage*)kmalloc(
            sizeof(*node));
        uintptr_t phys = node ? pmm_alloc_user_page() : 0;
        if (!node || !phys) {
            if (phys) (void)pmm_frame_release(phys);
            if (node) kfree(node);
            break;
        }

        uint64_t offset = i * USER_PAGE_SIZE;
        size_t chunk = (req.byte_length - offset < USER_PAGE_SIZE)
            ? (size_t)(req.byte_length - offset) : USER_PAGE_SIZE;
        uint8_t* dst = (uint8_t*)physical_to_kernel(phys);
        if (copy_from_rpc(message, dst,
                          (uintptr_t)(req.user_buffer + offset), chunk) < 0) {
            (void)pmm_frame_release(phys);
            kfree(node);
            object_release(&caller_pager->base);
            return (uint64_t)(int64_t)NEVA_STATUS_FAULT;
        }
        for (size_t b = chunk; b < USER_PAGE_SIZE; b++) {
            dst[b] = 0;
        }
        node->physical_address = phys;
        node->object_generation = req.expected_generation;
        node->page_index = page_index;

        NevaStatus commit = vm_object_resident_commit_owned(object, node);
        if (commit != NEVA_STATUS_OK) {
            (void)pmm_frame_release(phys);
            kfree(node);
            if (commit == NEVA_STATUS_ALREADY_EXISTS) continue;
            break;
        }
    }

    object_release(&caller_pager->base);
    return NEVA_STATUS_OK;
}
#endif

#ifndef NEVA_HOST_TEST
extern int vm_object_evict_mapped_clean_page(VmObject* object,
                                             uint64_t expected_generation,
                                             uint64_t page_index);
#endif

int pager_evict_one_clean_lru(PagerObject* pager) {
    if (!pager) return 0;
    VmObject* victim_obj = NULL;
    uint64_t victim_page_index = 0;
    uint64_t victim_gen = 0;
#ifndef NEVA_HOST_TEST
    VmObject* mapped_victim_obj = NULL;
    uint64_t mapped_victim_page_index = 0;
    uint64_t mapped_victim_gen = 0;
#endif

    uint64_t pager_irq_state = spinlock_acquire_irqsave(&pager->lock);
    for (VmObjectResidentPage* page = pager->lru_tail; page;
         page = page->lru_prev) {
        if (!page->owner_object
            || page->dirty_generation != 0
            || page->pending_dirty_generation != 0
            || page->writeback_generation != 0
            || pmm_frame_pincount(page->physical_address) != 0) {
            continue;
        }
        int in_flight = 0;
        for (PagerRequestRecord* req = pager->requests; req; req = req->next) {
            if (req->object == page->owner_object
                && req->page_index == page->page_index) {
                in_flight = 1;
                break;
            }
        }
        if (in_flight) continue;
        if (pmm_frame_refcount(page->physical_address) == 1U) {
            victim_obj = (VmObject*)object_acquire(&page->owner_object->base);
            victim_page_index = page->page_index;
            victim_gen = page->object_generation;
            break;
        }
#ifndef NEVA_HOST_TEST
        if (!mapped_victim_obj) {
            mapped_victim_obj =
                (VmObject*)object_acquire(&page->owner_object->base);
            mapped_victim_page_index = page->page_index;
            mapped_victim_gen = page->object_generation;
        }
#endif
    }
    spinlock_release(&pager->lock);
    spinlock_irq_restore(pager_irq_state);

    if (!victim_obj) {
#ifndef NEVA_HOST_TEST
        if (!mapped_victim_obj) return 0;
        int evicted_mapped = vm_object_evict_mapped_clean_page(
            mapped_victim_obj, mapped_victim_gen, mapped_victim_page_index);
        object_release(&mapped_victim_obj->base);
        return evicted_mapped;
#else
        return 0;
#endif
    }
#ifndef NEVA_HOST_TEST
    if (mapped_victim_obj) object_release(&mapped_victim_obj->base);
#endif

    VmObjectResidentPage* evicted = NULL;
    uint64_t obj_irq_state = spinlock_acquire_irqsave(&victim_obj->lock);
    pager_irq_state = spinlock_acquire_irqsave(&pager->lock);
    if (victim_obj->pager == pager
        && victim_obj->generation == victim_gen) {
        VmObjectResidentPage* page = vm_object_resident_find_locked(
            victim_obj, victim_gen, victim_page_index);
        if (page
            && page->dirty_generation == 0
            && page->pending_dirty_generation == 0
            && page->writeback_generation == 0
            && pmm_frame_refcount(page->physical_address) == 1
            && pmm_frame_pincount(page->physical_address) == 0) {
            int in_flight = 0;
            for (PagerRequestRecord* req = pager->requests; req;
                 req = req->next) {
                if (req->object == victim_obj
                    && req->page_index == victim_page_index) {
                    in_flight = 1;
                    break;
                }
            }
            if (!in_flight && victim_obj->resident_pages > 0
                && pager->resident_pages > 0) {
                vm_object_resident_unlink_locked(victim_obj, page);
                victim_obj->resident_pages--;
                pager->resident_pages--;
                pager_object_record_evictions_locked(pager, 1);
                evicted = page;
            }
        }
    }
    spinlock_release(&pager->lock);
    spinlock_irq_restore(pager_irq_state);
    spinlock_release(&victim_obj->lock);
    spinlock_irq_restore(obj_irq_state);

    object_release(&victim_obj->base);
    if (!evicted) return 0;

    (void)pmm_frame_release(evicted->physical_address);
    kfree(evicted);
    return 1;
}

static void vm_object_ensure_rmap_hooks(void) {
#ifndef NEVA_HOST_TEST
    static uint8_t registered = 0;
    if (!__atomic_load_n(&registered, __ATOMIC_ACQUIRE)) {
        vm_area_register_rmap_hooks(vm_object_rmap_link, vm_object_rmap_unlink);
        __atomic_store_n(&registered, 1U, __ATOMIC_RELEASE);
    }
#endif
}

void vm_object_rmap_link(void* object_ptr, VmArea* area, void* owner_state) {
    VmObject* object = (VmObject*)object_ptr;
    if (!object || !area) return;
    uint64_t irq_state = spinlock_acquire_irqsave(&object->rmap_lock);
    if (!area->rmap_linked) {
        area->rmap_owner = owner_state;
        area->rmap_prev = NULL;
        area->rmap_next = object->rmap_head;
        if (object->rmap_head) object->rmap_head->rmap_prev = area;
        object->rmap_head = area;
        area->rmap_linked = 1U;
        object->rmap_vma_count++;
        __atomic_store_n(&object->rmap_generation,
                         object->rmap_generation + 1U, __ATOMIC_RELEASE);
    }
    spinlock_release(&object->rmap_lock);
    spinlock_irq_restore(irq_state);
}

void vm_object_rmap_unlink(void* object_ptr, VmArea* area, void* owner_state) {
    (void)owner_state;
    VmObject* object = (VmObject*)object_ptr;
    if (!object || !area) return;
    uint64_t irq_state = spinlock_acquire_irqsave(&object->rmap_lock);
    if (area->rmap_linked) {
        if (area->rmap_prev) area->rmap_prev->rmap_next = area->rmap_next;
        else if (object->rmap_head == area) object->rmap_head = area->rmap_next;
        if (area->rmap_next) area->rmap_next->rmap_prev = area->rmap_prev;
        area->rmap_prev = NULL;
        area->rmap_next = NULL;
        area->rmap_owner = NULL;
        area->rmap_linked = 0U;
        if (object->rmap_vma_count > 0U) object->rmap_vma_count--;
    }
    spinlock_release(&object->rmap_lock);
    spinlock_irq_restore(irq_state);
}

NevaStatus vm_object_add_seals(VmObject* object, uint32_t seals,
                               uint32_t* current_seals_out) {
    if (!object || (seals & ~VM_OBJECT_SEAL_MASK) != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (seals == 0) {
        uint64_t irq_state = spinlock_acquire_irqsave(&object->lock);
        uint32_t cur = object->seals;
        spinlock_release(&object->lock);
        spinlock_irq_restore(irq_state);
        if (current_seals_out) *current_seals_out = cur;
        return NEVA_STATUS_OK;
    }

    NevaStatus status = NEVA_STATUS_OK;
    uint32_t result_seals = 0;
#ifndef NEVA_HOST_TEST
    for (uint32_t attempt = 0; attempt < 8U; attempt++) {
        VmObjectSpaceSet space_set = { 0 };
        if ((seals & VM_OBJECT_SEAL_WRITE) != 0) {
            status = vm_object_space_set_collect(object, &space_set);
            if (status != NEVA_STATUS_OK) return status;
        }
        uint64_t irq_state = spinlock_acquire_irqsave(&object->lock);
        status = NEVA_STATUS_OK;
        int retry = 0;
        if (object->revoked) {
            status = NEVA_STATUS_STALE;
        } else if ((object->seals & VM_OBJECT_SEAL_SEAL) != 0) {
            status = NEVA_STATUS_ACCESS_DENIED;
        } else if ((seals & VM_OBJECT_SEAL_WRITE) != 0
                   && __atomic_load_n(&object->rmap_generation,
                                      __ATOMIC_ACQUIRE)
                          != space_set.rmap_generation) {
            retry = 1;
        }
        if (!retry && status == NEVA_STATUS_OK
            && (seals & VM_OBJECT_SEAL_WRITE) != 0) {
            __atomic_store_n(&object->sealing_write, 1U, __ATOMIC_RELEASE);
            for (uint32_t i = 0; i < space_set.count && status == NEVA_STATUS_OK;
                 i++) {
                AddressSpace* as = space_set.spaces[i];
                uint64_t vm_irq = vm_address_lock(&as->vm);
                for (const VmArea* area = as->vm.areas.head; area;
                     area = area->next) {
                    if (area->kind == VM_AREA_VM_OBJECT && area->object == object
                        && (area->map_flags & VM_MAP_SHARED) != 0
                        && (area->prot & VM_PROT_WRITE) != 0) {
                        status = NEVA_STATUS_BUSY;
                        break;
                    }
                }
                vm_address_unlock(&as->vm, vm_irq);
            }
            if (status == NEVA_STATUS_OK
                && __atomic_load_n(&object->rmap_generation, __ATOMIC_ACQUIRE)
                       != space_set.rmap_generation) {
                retry = 1;
            }
        }
        result_seals = object->seals;
        if (!retry && status == NEVA_STATUS_OK) {
            result_seals = object->seals | seals;
            __atomic_store_n(&object->seals, result_seals, __ATOMIC_RELEASE);
        }
        __atomic_store_n(&object->sealing_write, 0U, __ATOMIC_RELEASE);
        spinlock_release(&object->lock);
        spinlock_irq_restore(irq_state);
        vm_object_space_set_release(&space_set);
        if (!retry) break;
        status = NEVA_STATUS_BUSY;
    }
#else
    uint64_t irq_state = spinlock_acquire_irqsave(&object->lock);
    if (object->revoked) {
        status = NEVA_STATUS_STALE;
    } else if ((object->seals & VM_OBJECT_SEAL_SEAL) != 0) {
        status = NEVA_STATUS_ACCESS_DENIED;
    }
    result_seals = object->seals;
    if (status == NEVA_STATUS_OK) {
        result_seals = object->seals | seals;
        __atomic_store_n(&object->seals, result_seals, __ATOMIC_RELEASE);
    }
    spinlock_release(&object->lock);
    spinlock_irq_restore(irq_state);
#endif
    if (status == NEVA_STATUS_OK && current_seals_out) {
        *current_seals_out = result_seals;
    }
    return status;
}

NevaStatus vm_object_revoke(VmObject* object) {
    if (!object) return NEVA_STATUS_INVALID_ARGUMENT;

#ifndef NEVA_HOST_TEST
    for (uint32_t attempt = 0; attempt < 8U; attempt++) {
        VmObjectSpaceSet space_set = { 0 };
        NevaStatus status = vm_object_space_set_collect(object, &space_set);
        if (status != NEVA_STATUS_OK) return status;

        uint64_t irq_state = spinlock_acquire_irqsave(&object->lock);
        __atomic_store_n(&object->revoked, 1U, __ATOMIC_RELEASE);
        if (object->generation < UINT64_MAX) {
            object->generation++;
        }
        for (uint32_t i = 0; i < space_set.count; i++) {
            AddressSpace* as = space_set.spaces[i];
            uint64_t vm_irq = vm_address_lock(&as->vm);
            for (const VmArea* area = as->vm.areas.head; area;
                 area = area->next) {
                if (area->kind != VM_AREA_VM_OBJECT || area->object != object) {
                    continue;
                }
                (void)vm_fault_page_cancel_range(&as->vm, area->start,
                                                 area->end);
                mmu_unmap_range(as, area->start, area->end);
                mmu_prune_empty_user_tables(as, area->start, area->end);
            }
            vm_address_unlock(&as->vm, vm_irq);
        }
        int changed = __atomic_load_n(&object->rmap_generation,
                                      __ATOMIC_ACQUIRE)
            != space_set.rmap_generation;
        spinlock_release(&object->lock);
        spinlock_irq_restore(irq_state);
        vm_object_space_set_release(&space_set);
        if (!changed) return NEVA_STATUS_OK;
    }
    return NEVA_STATUS_BUSY;
#else
    uint64_t irq_state = spinlock_acquire_irqsave(&object->lock);
    __atomic_store_n(&object->revoked, 1U, __ATOMIC_RELEASE);
    if (object->generation < UINT64_MAX) {
        object->generation++;
    }
    spinlock_release(&object->lock);
    spinlock_irq_restore(irq_state);
    return NEVA_STATUS_OK;
#endif
}

static NevaStatus vm_object_resize(VmObject* object, NevaThread* caller,
                                   uint64_t new_size);

static uint64_t vm_object_rpc(NevaObject* base, const NevaMessage* message) {
    if (!base || !message || !message->caller) {
        return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (message->method == VM_OBJECT_RPC_RESIZE) {
        if (message->arg1 != 0 || message->arg2 != 0) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        return (uint64_t)(int64_t)vm_object_resize(
            (VmObject*)base, message->caller, message->arg0);
    }
    if (message->method == VM_OBJECT_RPC_PREFILL) {
#ifndef NEVA_HOST_TEST
        return vm_object_rpc_prefill((VmObject*)base, message);
#else
        return (uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED;
#endif
    }
    if (message->method == VM_OBJECT_RPC_SEAL) {
        if (message->arg0 > UINT32_MAX || message->arg1 != 0
            || message->arg2 != 0) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        uint32_t current_seals = 0;
        NevaStatus status = vm_object_add_seals(
            (VmObject*)base, (uint32_t)message->arg0, &current_seals);
        if (status != NEVA_STATUS_OK) {
            return (uint64_t)(int64_t)status;
        }
        return (uint64_t)current_seals;
    }
    if (message->method == VM_OBJECT_RPC_REVOKE) {
        if (message->arg0 != 0 || message->arg1 != 0 || message->arg2 != 0) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        return (uint64_t)(int64_t)vm_object_revoke((VmObject*)base);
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
    if (object->revoked) {
        spinlock_release(&object->lock);
        spinlock_irq_restore(irq_state);
        return NEVA_STATUS_STALE;
    }
    if (page_index >= object->size_bytes / USER_PAGE_SIZE) {
        spinlock_release(&object->lock);
        spinlock_irq_restore(irq_state);
        return NEVA_STATUS_NOT_FOUND;
    }
    VmObjectResidentPage* existing = vm_object_resident_find_locked(
        object, object->generation, page_index);
    if (existing) {
        NevaStatus status = pmm_frame_acquire(existing->physical_address) == 0
            ? NEVA_STATUS_OK : NEVA_STATUS_BAD_STATE;
        if (status == NEVA_STATUS_OK) {
            *physical_address_out = existing->physical_address;
            *generation_out = object->generation;
        }
        spinlock_release(&object->lock);
        spinlock_irq_restore(irq_state);
        return status;
    }
    if (object->resident_pages >= VM_LIMIT_RESIDENT_PAGES) {
        spinlock_release(&object->lock);
        spinlock_irq_restore(irq_state);
        audit_metric_add(AUDIT_METRIC_QUOTA_REJECT, 1);
        return NEVA_STATUS_QUOTA_EXCEEDED;
    }
    spinlock_release(&object->lock);
    spinlock_irq_restore(irq_state);

    // Charge global anonymous VMO quota before allocating user memory.
    if (!anon_vmo_resident_try_reserve()) {
        audit_metric_add(AUDIT_METRIC_QUOTA_REJECT, 1);
        return NEVA_STATUS_QUOTA_EXCEEDED;
    }

    vm_object_maybe_grow_buckets(object);

    // Allocate from user pool so anonymous VMOs never consume system_reserve_pages.
    uintptr_t physical = pmm_alloc_user_page();
    if (physical == 0) {
        anon_vmo_resident_release(1U);
        return NEVA_STATUS_NO_MEMORY;
    }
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
        anon_vmo_resident_release(1U);
        return NEVA_STATUS_NO_MEMORY;
    }

    irq_state = spinlock_acquire_irqsave(&object->lock);
    if (object->revoked || page_index >= object->size_bytes / USER_PAGE_SIZE) {
        NevaStatus err = object->revoked
            ? NEVA_STATUS_STALE : NEVA_STATUS_NOT_FOUND;
        spinlock_release(&object->lock);
        spinlock_irq_restore(irq_state);
        kfree(node);
        (void)pmm_frame_release(physical);
        anon_vmo_resident_release(1U);
        return err;
    }
    existing = vm_object_resident_find_locked(
        object, object->generation, page_index);
    if (existing) {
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
        anon_vmo_resident_release(1U);
        return status;
    }
    if (object->resident_pages >= VM_LIMIT_RESIDENT_PAGES) {
        spinlock_release(&object->lock);
        spinlock_irq_restore(irq_state);
        kfree(node);
        (void)pmm_frame_release(physical);
        anon_vmo_resident_release(1U);
        audit_metric_add(AUDIT_METRIC_QUOTA_REJECT, 1);
        return NEVA_STATUS_QUOTA_EXCEEDED;
    }
    if (pmm_frame_acquire(physical) != 0) {
        spinlock_release(&object->lock);
        spinlock_irq_restore(irq_state);
        kfree(node);
        (void)pmm_frame_release(physical);
        anon_vmo_resident_release(1U);
        return NEVA_STATUS_BAD_STATE;
    }
    *node = (VmObjectResidentPage){
        .physical_address = physical,
        .object_generation = object->generation,
        .page_index = page_index,
    };
    vm_object_resident_insert_locked(object, node);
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
    if (object->revoked) {
        spinlock_release(&object->lock);
        spinlock_irq_restore(irq_state);
        return NEVA_STATUS_STALE;
    }
    if (new_size > object->size_bytes
        && (object->seals & VM_OBJECT_SEAL_GROW) != 0) {
        spinlock_release(&object->lock);
        spinlock_irq_restore(irq_state);
        return NEVA_STATUS_ACCESS_DENIED;
    }
    if (new_size < object->size_bytes
        && (object->seals & VM_OBJECT_SEAL_SHRINK) != 0) {
        spinlock_release(&object->lock);
        spinlock_irq_restore(irq_state);
        return NEVA_STATUS_ACCESS_DENIED;
    }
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
    uint64_t dropped_count = 0;
    VmObjectResidentPage* page = object->resident;
    while (page) {
        VmObjectResidentPage* next = page->next;
        if (page->page_index >= keep_pages) {
            vm_object_resident_unlink_locked(object, page);
            page->next = dropped;
            dropped = page;
            dropped_count++;
        }
        page = next;
    }
    object->size_bytes = new_size;
    if (object->resident_pages >= dropped_count) {
        object->resident_pages -= dropped_count;
    } else {
        object->resident_pages = 0;
    }
    spinlock_release(&object->lock);
    spinlock_irq_restore(irq_state);

#ifndef NEVA_HOST_TEST
    if (dropped_count != 0) {
        anon_vmo_resident_release(dropped_count);
    }
#endif

    while (dropped) {
        VmObjectResidentPage* next = dropped->next;
        (void)pmm_frame_release(dropped->physical_address);
        kfree(dropped);
        dropped = next;
    }
    return NEVA_STATUS_OK;
}

NevaStatus vm_object_resize_pager_grow(VmObject* object, NevaThread* caller,
                                       uint64_t new_size) {
    if (!object || !object->pager
        || (object->flags
            & (VM_OBJECT_FLAG_PAGER_BACKED | VM_OBJECT_FLAG_RESIZABLE))
               != (VM_OBJECT_FLAG_PAGER_BACKED | VM_OBJECT_FLAG_RESIZABLE)
        || new_size < USER_PAGE_SIZE || new_size > NEVA_VMO_MAX_SIZE
        || (new_size & (USER_PAGE_SIZE - 1U)) != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (!caller || !caller->service_domain
        || (NevaObject*)caller->service_domain
               != object->pager->service_domain) {
        return NEVA_STATUS_ACCESS_DENIED;
    }

    uint64_t obj_irq = spinlock_acquire_irqsave(&object->lock);
    uint64_t pager_irq = spinlock_acquire_irqsave(&object->pager->lock);
    NevaStatus status = NEVA_STATUS_OK;
    uint64_t old_generation = object->generation;
    if (object->revoked || object->pager_generation != object->pager->generation) {
        status = NEVA_STATUS_STALE;
    } else if (new_size < object->size_bytes) {
        status = NEVA_STATUS_NOT_SUPPORTED;
    } else if (new_size > object->size_bytes) {
        if ((object->seals & VM_OBJECT_SEAL_GROW) != 0) {
            status = NEVA_STATUS_ACCESS_DENIED;
        } else if (old_generation == UINT64_MAX) {
            status = NEVA_STATUS_LIMIT_REACHED;
        } else {
            for (PagerRequestRecord* request = object->pager->requests;
                 request; request = request->next) {
                if (request->object != object
                    || request->state == PAGER_REQUEST_STATE_TERMINAL) {
                    continue;
                }
                if (request->object_generation != old_generation) {
                    status = NEVA_STATUS_BAD_STATE;
                    break;
                }
                if (request->state != PAGER_REQUEST_STATE_ACTIVE) {
                    status = NEVA_STATUS_BUSY;
                    break;
                }
            }
            if (status == NEVA_STATUS_OK) {
                uint64_t new_generation = old_generation + 1U;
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
        }
    }
    spinlock_release(&object->pager->lock);
    spinlock_irq_restore(pager_irq);
    spinlock_release(&object->lock);
    spinlock_irq_restore(obj_irq);
    return status;
}

static NevaStatus vm_object_resize(VmObject* object, NevaThread* caller,
                                   uint64_t new_size) {
    if (!object) return NEVA_STATUS_INVALID_ARGUMENT;
    if ((object->flags & VM_OBJECT_FLAG_PAGER_BACKED) != 0
        && object->pager != NULL) {
        return vm_object_resize_pager_grow(object, caller, new_size);
    }
    return vm_object_resize_anonymous(object, new_size);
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

    uint64_t object_id = allocate_vm_object_id();
    if (object_id == 0) {
        kfree(object);
        return NULL;
    }

    object_init_typed(&object->base, &vm_object_vtable,
                      NEVA_OBJECT_VM_OBJECT);
    vm_object_ensure_rmap_hooks();
    spinlock_init(&object->rmap_lock);
    object->object_id = object_id;
    object->generation = 1;
    object->size_bytes = size_bytes;
    object->next_dirty_generation = 1;
    object->pager = NULL;
    object->max_prot = max_prot;
    object->flags = VM_OBJECT_FLAG_ANONYMOUS | flags;
    object->resident_buckets = object->resident_inline_buckets;
    object->resident_bucket_mask = VM_OBJECT_INLINE_BUCKETS - 1U;
    return object;
}

VmObject* vm_object_create_device_aperture(NevaObject* owner,
                                            uintptr_t physical_base,
                                            uint64_t size_bytes,
                                            VmProt max_prot,
                                            uint32_t mmio_flags) {
    if (!owner || size_bytes == 0 || size_bytes > NEVA_VMO_MAX_SIZE
        || (physical_base & (USER_PAGE_SIZE - 1)) != 0
        || (size_bytes & (USER_PAGE_SIZE - 1)) != 0
        || (max_prot & VM_PROT_EXEC) != 0
        || (max_prot & VM_PROT_READ) == 0) {
        return NULL;
    }
    VmObject* object = (VmObject*)kmalloc(sizeof(VmObject));
    if (!object) return NULL;

    uint64_t object_id = allocate_vm_object_id();
    if (object_id == 0) {
        kfree(object);
        return NULL;
    }

    object_init_typed(&object->base, &vm_object_vtable,
                      NEVA_OBJECT_VM_OBJECT);
    vm_object_ensure_rmap_hooks();
    spinlock_init(&object->rmap_lock);
    object->object_id = object_id;
    object->generation = 1;
    object->size_bytes = size_bytes;
    object->next_dirty_generation = 1;
    object->max_prot = max_prot;
    object->flags = VM_OBJECT_FLAG_DEVICE_APERTURE;
    object->device_physical_base = physical_base;
    object->device_owner = object_acquire(owner);
    object->device_mmio_flags = mmio_flags;
    object->resident_buckets = object->resident_inline_buckets;
    object->resident_bucket_mask = VM_OBJECT_INLINE_BUCKETS - 1U;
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

    uint64_t object_id = allocate_vm_object_id();
    if (object_id == 0) {
        object_release(&retained->base);
        kfree(object);
        if (status_out) *status_out = NEVA_STATUS_LIMIT_REACHED;
        return NULL;
    }

    object_init_typed(&object->base, &vm_object_vtable,
                      NEVA_OBJECT_VM_OBJECT);
    vm_object_ensure_rmap_hooks();
    spinlock_init(&object->rmap_lock);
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
    object->resident_buckets = object->resident_inline_buckets;
    object->resident_bucket_mask = VM_OBJECT_INLINE_BUCKETS - 1U;
    if (status_out) *status_out = NEVA_STATUS_OK;
    return object;
}
