#include "physical_access.h"
#include "pager_request.h"

#include <stddef.h>

#include "arch_cpu.h"
#include "frame_grant.h"
#include "handle.h"
#include "pager_object.h"
#include "pager_dependency.h"
#include "pmm.h"
#include "service_runtime.h"
#include "thread.h"
#include "vm.h"
#include "vm_object.h"
#include "audit_metrics.h"
#ifndef NEVA_HOST_TEST
#include "service/service_internal.h"
extern void pager_writeback_abort_all(PagerObject* pager,
                                      NevaStatus terminal_status,
                                      NevaThread* server);
#endif

extern void* kmalloc(size_t size);
extern void kfree(void* pointer);

#define PAGER_ACTIVE_REGISTRY_CAP 64U

static struct {
    SpinLock lock;
    PagerObject* entries[PAGER_ACTIVE_REGISTRY_CAP];
    uint32_t count;
} g_active_pagers;

#ifndef NEVA_HOST_TEST
static void pager_active_registry_add(PagerObject* pager) {
    if (!pager) return;
    uint64_t irq = spinlock_acquire_irqsave(&g_active_pagers.lock);
    uint32_t free_slot = PAGER_ACTIVE_REGISTRY_CAP;
    for (uint32_t i = 0U; i < PAGER_ACTIVE_REGISTRY_CAP; i++) {
        if (g_active_pagers.entries[i] == pager) {
            spinlock_release(&g_active_pagers.lock);
            spinlock_irq_restore(irq);
            return;
        }
        if (g_active_pagers.entries[i] == NULL
            && free_slot == PAGER_ACTIVE_REGISTRY_CAP) {
            free_slot = i;
        }
    }
    if (free_slot < PAGER_ACTIVE_REGISTRY_CAP) {
        g_active_pagers.entries[free_slot] =
            (PagerObject*)object_acquire(&pager->base);
        __atomic_store_n(&g_active_pagers.count, g_active_pagers.count + 1U,
                         __ATOMIC_RELEASE);
    }
    spinlock_release(&g_active_pagers.lock);
    spinlock_irq_restore(irq);
}
#endif

static void pager_active_registry_remove(PagerObject* pager) {
    if (!pager) return;
    if (__atomic_load_n(&g_active_pagers.count, __ATOMIC_ACQUIRE) == 0U) {
        return;
    }
    PagerObject* removed = NULL;
    uint64_t irq = spinlock_acquire_irqsave(&g_active_pagers.lock);
    for (uint32_t i = 0U; i < PAGER_ACTIVE_REGISTRY_CAP; i++) {
        if (g_active_pagers.entries[i] == pager) {
            removed = g_active_pagers.entries[i];
            g_active_pagers.entries[i] = NULL;
            if (g_active_pagers.count > 0U) {
                __atomic_store_n(&g_active_pagers.count,
                                 g_active_pagers.count - 1U,
                                 __ATOMIC_RELEASE);
            }
            break;
        }
    }
    spinlock_release(&g_active_pagers.lock);
    spinlock_irq_restore(irq);
    if (removed) object_release(&removed->base);
}

static void pager_active_registry_maybe_prune(PagerObject* pager) {
    if (!pager) return;
    if (__atomic_load_n(&g_active_pagers.count, __ATOMIC_ACQUIRE) == 0U) {
        return;
    }
    uint64_t irq = spinlock_acquire_irqsave(&pager->lock);
    int idle = (pager->requests == NULL && pager->writebacks == NULL);
    spinlock_release(&pager->lock);
    spinlock_irq_restore(irq);
    if (idle) pager_active_registry_remove(pager);
}

int pager_binding_is_live(PagerObject* pager) {
    if (!pager || !pager->service_port) return 0;
#ifndef NEVA_HOST_TEST
    NevaServicePort* port = (NevaServicePort*)pager->service_port;
    uint64_t irq = spinlock_acquire_irqsave(&port->lock);
    NevaServiceBinding* binding = port->current_binding;
    int live = binding != NULL
        && binding->state == NEVA_SERVICE_BINDING_CURRENT
        && port->generation == pager->service_port_generation
        && binding->generation == pager->service_port_generation;
    spinlock_release(&port->lock);
    spinlock_irq_restore(irq);
    return live;
#else
    return 1;
#endif
}

void pager_request_abort_all(PagerObject* pager, NevaStatus terminal_status,
                             NevaThread* server);
void pager_object_retire_binding(PagerObject* pager, NevaThread* server);

static struct {
    _Alignas(64) uint64_t next_cookie;
#if __GCC_ATOMIC_LLONG_LOCK_FREE < 2
    SpinLock lock;
#endif
} g_pager_cookie = { .next_cookie = 1 };

typedef struct {
    PagerObject* pager;
    uint64_t cookie;
} PagerDeliveryContext;

static uint64_t allocate_cookie(void) {
#if __GCC_ATOMIC_LLONG_LOCK_FREE >= 2
    uint64_t cookie = __atomic_load_n(&g_pager_cookie.next_cookie, __ATOMIC_RELAXED);
    while (cookie != 0) {
        if (__atomic_compare_exchange_n(&g_pager_cookie.next_cookie, &cookie, cookie + 1U,
                                        1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            return cookie;
        }
    }
    return 0;
#else
    uint64_t irq = spinlock_acquire_irqsave(&g_pager_cookie.lock);
    uint64_t cookie = g_pager_cookie.next_cookie;
    if (g_pager_cookie.next_cookie != 0) g_pager_cookie.next_cookie++;
    spinlock_release(&g_pager_cookie.lock);
    spinlock_irq_restore(irq);
    return cookie;
#endif
}

static int access_allowed(const VmObject* object, PagerAccess access) {
    if (!object) return 0;
    if (access == PAGER_ACCESS_READ) {
        return (object->max_prot & VM_PROT_READ) != 0;
    }
    if (access == PAGER_ACCESS_WRITE) {
        return (object->max_prot & VM_PROT_WRITE) != 0;
    }
    if (access == PAGER_ACCESS_EXECUTE) {
        return (object->max_prot & VM_PROT_EXEC) != 0;
    }
    return 0;
}

static PagerRequestRecord* find_key_locked(PagerObject* pager,
                                           uint64_t object_id,
                                           uint64_t object_generation,
                                           uint64_t page_index) {
    for (PagerRequestRecord* request = pager->requests;
         request; request = request->next) {
        if (request->object_id == object_id
            && request->object_generation == object_generation
            && request->page_index == page_index
            && request->state != PAGER_REQUEST_STATE_TERMINAL) {
            return request;
        }
    }
    return NULL;
}

static PagerRequestRecord* find_cookie_locked(PagerObject* pager,
                                              uint64_t cookie) {
    for (PagerRequestRecord* request = pager->requests;
         request; request = request->next) {
        if (request->cookie == cookie) return request;
    }
    return NULL;
}

static int detach_request_locked(PagerObject* pager,
                                 PagerRequestRecord* target) {
    PagerRequestRecord* previous = NULL;
    for (PagerRequestRecord* request = pager->requests;
         request; request = request->next) {
        if (request != target) {
            previous = request;
            continue;
        }
        if (previous) previous->next = request->next;
        else pager->requests = request->next;
        request->next = NULL;
        return 1;
    }
    return 0;
}

static void release_request(PagerRequestRecord* request) {
    if (!request) return;
    object_release(request->grant ? &request->grant->base : NULL);
    object_release(request->object ? &request->object->base : NULL);
    kfree(request);
}

static void waiter_link_locked(PagerRequestRecord* request,
                               PagerRequestWaiter* waiter) {
    waiter->previous = request->wait_tail;
    waiter->next = NULL;
    if (request->wait_tail) request->wait_tail->next = waiter;
    else request->wait_head = waiter;
    request->wait_tail = waiter;
    request->waiter_count++;
    waiter->linked = 1;
}

static int waiter_unlink_locked(PagerRequestRecord* request,
                                PagerRequestWaiter* waiter) {
    if (!request || !waiter || !waiter->linked
        || waiter->request != request) {
        return 0;
    }
    if (waiter->previous) waiter->previous->next = waiter->next;
    else if (request->wait_head == waiter) request->wait_head = waiter->next;
    if (waiter->next) waiter->next->previous = waiter->previous;
    else if (request->wait_tail == waiter) {
        request->wait_tail = waiter->previous;
    }
    waiter->previous = NULL;
    waiter->next = NULL;
    waiter->linked = 0;
    if (request->waiter_count > 0) request->waiter_count--;
    return 1;
}

static PagerRequestRecord* waiter_drop_borrow(PagerRequestWaiter* waiter) {
    if (!waiter || !waiter->pager || !waiter->request) return NULL;
    PagerRequestRecord* release = NULL;
    uint64_t irq_state = spinlock_acquire_irqsave(&waiter->pager->lock);
    PagerRequestRecord* request = find_cookie_locked(
        waiter->pager, waiter->request->cookie);
    if (request == waiter->request && request->snapshot_refs > 0) {
        request->snapshot_refs--;
        if (request->snapshot_refs == 0
            && request->state == PAGER_REQUEST_STATE_TERMINAL
            && detach_request_locked(waiter->pager, request)) {
            release = request;
        }
    }
    spinlock_release(&waiter->pager->lock);
    spinlock_irq_restore(irq_state);
    return release;
}

static void waiter_destroy(PagerRequestWaiter* waiter) {
    if (!waiter) return;
    PagerRequestRecord* release = waiter_drop_borrow(waiter);
    vm_address_unpin(&waiter->address_space->vm);
    scheduler_thread_release(waiter->thread);
    kfree(waiter);
    release_request(release);
}

NevaStatus pager_request_waiter_pin(PagerRequestWaiter* waiter) {
    if (!waiter) return NEVA_STATUS_INVALID_ARGUMENT;
    uint64_t irq_state = spinlock_acquire_irqsave(&waiter->lifetime_lock);
    NevaStatus status = NEVA_STATUS_OK;
    if (waiter->references == 0) {
        status = NEVA_STATUS_STALE;
    } else if (waiter->references == UINT32_MAX) {
        status = NEVA_STATUS_LIMIT_REACHED;
    } else {
        waiter->references++;
    }
    spinlock_release(&waiter->lifetime_lock);
    spinlock_irq_restore(irq_state);
    return status;
}

void pager_request_waiter_unpin(PagerRequestWaiter* waiter) {
    if (!waiter) return;
    uint64_t irq_state = spinlock_acquire_irqsave(&waiter->lifetime_lock);
    int destroy = 0;
    if (waiter->references > 0) {
        waiter->references--;
        destroy = waiter->references == 0;
    }
    spinlock_release(&waiter->lifetime_lock);
    spinlock_irq_restore(irq_state);
    if (destroy) waiter_destroy(waiter);
}

static void rollback_preparing(PagerObject* pager,
                               PagerRequestRecord* request) {
    uint64_t irq_state = spinlock_acquire_irqsave(&pager->lock);
    if (request->state == PAGER_REQUEST_STATE_PREPARING) {
        (void)detach_request_locked(pager, request);
        if (pager->in_flight_requests > 0) pager->in_flight_requests--;
    }
    spinlock_release(&pager->lock);
    spinlock_irq_restore(irq_state);
    release_request(request);
}

static int object_page_is_resident_locked(const VmObject* object,
                                          uint64_t page_index) {
    return vm_object_resident_find_locked(
        object, object->generation, page_index) != NULL;
}

NevaStatus pager_request_begin(PagerObject* pager, VmObject* object,
                               uint64_t page_index, PagerAccess access,
                               PagerRequestSnapshot* snapshot) {
    if (!pager || !object || !snapshot || snapshot->pager
        || snapshot->request || snapshot->grant || snapshot->cookie
        || snapshot->created
        || object->pager != pager
        || (object->flags & VM_OBJECT_FLAG_PAGER_BACKED) == 0
        || page_index >= object->size_bytes / USER_PAGE_SIZE) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (access != PAGER_ACCESS_READ && access != PAGER_ACCESS_WRITE
        && access != PAGER_ACCESS_EXECUTE) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (!access_allowed(object, access)) {
        return NEVA_STATUS_ACCESS_DENIED;
    }
#ifndef NEVA_HOST_TEST
    if (!pager_binding_is_live(pager)) {
        pager_object_retire_binding(pager, NULL);
        return NEVA_STATUS_PEER_CLOSED;
    }
#endif

    PagerRequestRecord* candidate = (PagerRequestRecord*)kmalloc(
        sizeof(PagerRequestRecord));
    if (!candidate) return NEVA_STATUS_NO_MEMORY;
    candidate->object = (VmObject*)object_acquire(&object->base);
    candidate->cookie = allocate_cookie();
    if (candidate->cookie == 0) {
        release_request(candidate);
        return NEVA_STATUS_LIMIT_REACHED;
    }

    int evicted_retry = 0;
retry_begin:
    uint64_t object_irq_state = spinlock_acquire_irqsave(&object->lock);
    uint64_t pager_irq_state = spinlock_acquire_irqsave(&pager->lock);
    NevaStatus status = NEVA_STATUS_OK;
    if (object->pager != pager || object->pager_id != pager->pager_id) {
        status = NEVA_STATUS_BAD_HANDLE;
    } else if (object->revoked
               || object->pager_generation != pager->generation
               || page_index >= object->size_bytes / USER_PAGE_SIZE) {
        status = NEVA_STATUS_STALE;
    } else if (object_page_is_resident_locked(object, page_index)) {
        status = NEVA_STATUS_ALREADY_EXISTS;
    }
    PagerRequestRecord* existing = status == NEVA_STATUS_OK
        ? find_key_locked(pager, object->object_id, object->generation,
                          page_index)
        : NULL;
    int try_lru_evict = 0;
    if (existing && existing->state == PAGER_REQUEST_STATE_ACTIVE) {
        if (existing->snapshot_refs == UINT32_MAX) {
            status = NEVA_STATUS_LIMIT_REACHED;
        } else {
            existing->snapshot_refs++;
            snapshot->pager = pager;
            snapshot->request = existing;
            snapshot->grant = existing->grant;
            snapshot->cookie = existing->cookie;
            snapshot->created = 0;
        }
    } else if (existing) {
        status = NEVA_STATUS_BUSY;
    } else if (status == NEVA_STATUS_OK) {
        uint64_t resident_limit = pager->cache_limit_pages;
        uint64_t in_flight_limit = resident_limit < PAGER_REQUEST_MAX_IN_FLIGHT
            ? resident_limit : PAGER_REQUEST_MAX_IN_FLIGHT;
        if (pager->resident_pages >= resident_limit
            || pager->in_flight_requests >= in_flight_limit
            || pager->in_flight_requests
                >= resident_limit - pager->resident_pages) {
            if (!evicted_retry && pager->resident_pages > 0
                && pager->in_flight_requests < in_flight_limit) {
                try_lru_evict = 1;
            } else {
                status = NEVA_STATUS_QUOTA_EXCEEDED;
                audit_metric_add(AUDIT_METRIC_QUOTA_REJECT, 1);
            }
        } else {
            candidate->object_id = object->object_id;
            candidate->object_generation = object->generation;
            candidate->page_index = page_index;
            candidate->access = access;
            candidate->state = PAGER_REQUEST_STATE_PREPARING;
            candidate->next = pager->requests;
            pager->requests = candidate;
            pager->in_flight_requests++;
        }
    }
    spinlock_release(&pager->lock);
    spinlock_irq_restore(pager_irq_state);
    spinlock_release(&object->lock);
    spinlock_irq_restore(object_irq_state);

    if (try_lru_evict) {
        evicted_retry = 1;
        if (pager_evict_one_clean_lru(pager)) {
            goto retry_begin;
        }
        audit_metric_add(AUDIT_METRIC_QUOTA_REJECT, 1);
        release_request(candidate);
        return NEVA_STATUS_QUOTA_EXCEEDED;
    }

    if (existing || status != NEVA_STATUS_OK) {
        release_request(candidate);
        return status;
    }

    FrameGrant* grant = frame_grant_create(
        pager, object, candidate->cookie, candidate->object_generation,
        page_index, &status);
    if (!grant) {
        rollback_preparing(pager, candidate);
        return status;
    }
    candidate->grant = (FrameGrant*)object_acquire(&grant->base);

    object_irq_state = spinlock_acquire_irqsave(&object->lock);
    pager_irq_state = spinlock_acquire_irqsave(&pager->lock);
    if (candidate->state != PAGER_REQUEST_STATE_PREPARING
        || find_cookie_locked(pager, candidate->cookie) != candidate
        || pager->generation != object->pager_generation
        || candidate->object_generation != object->generation
        || page_index >= object->size_bytes / USER_PAGE_SIZE) {
        status = NEVA_STATUS_STALE;
        (void)detach_request_locked(pager, candidate);
        if (pager->in_flight_requests > 0) pager->in_flight_requests--;
    } else {
        candidate->state = PAGER_REQUEST_STATE_ACTIVE;
        candidate->snapshot_refs = 1;
        snapshot->pager = pager;
        snapshot->request = candidate;
        snapshot->grant = grant;
        snapshot->cookie = candidate->cookie;
        snapshot->created = 1;
        status = NEVA_STATUS_OK;
    }
    spinlock_release(&pager->lock);
    spinlock_irq_restore(pager_irq_state);
    spinlock_release(&object->lock);
    spinlock_irq_restore(object_irq_state);
    if (status != NEVA_STATUS_OK) release_request(candidate);
    return status;
}

void pager_request_snapshot_release(PagerRequestSnapshot* snapshot) {
    if (!snapshot) return;
    PagerRequestRecord* release = NULL;
    if (snapshot->pager && snapshot->request) {
        uint64_t irq_state = spinlock_acquire_irqsave(
            &snapshot->pager->lock);
        PagerRequestRecord* request = find_cookie_locked(
            snapshot->pager, snapshot->cookie);
        if (request == snapshot->request && request->snapshot_refs > 0) {
            request->snapshot_refs--;
            if (request->snapshot_refs == 0
                && request->state == PAGER_REQUEST_STATE_TERMINAL
                && detach_request_locked(snapshot->pager, request)) {
                release = request;
            }
        }
        spinlock_release(&snapshot->pager->lock);
        spinlock_irq_restore(irq_state);
    }
    *snapshot = (PagerRequestSnapshot){ 0 };
    release_request(release);
}

static NevaStatus delivery_terminal_status(NevaStatus status) {
    if (status == NEVA_STATUS_NO_MEMORY || status == NEVA_STATUS_STALE
        || status == NEVA_STATUS_CANCELLED) {
        return status;
    }
    if (status == NEVA_STATUS_PEER_CLOSED
        || status == NEVA_STATUS_PEER_RESTARTED) {
        return NEVA_STATUS_PEER_CLOSED;
    }
    return NEVA_STATUS_IO;
}

static NevaStatus finish_termination(PagerObject* pager,
                                     PagerRequestRecord* request,
                                     NevaStatus terminal_status,
                                     NevaThread* mapped_thread);

static void drain_terminal_waiters(PagerObject* pager, uint64_t cookie) {
    for (;;) {
        PagerRequestWaiter* waiter = NULL;
        if (pager_request_waiter_take(pager, cookie, &waiter)
                != NEVA_STATUS_OK) {
            return;
        }
        (void)pager_request_waiter_wake(waiter);
    }
}

NevaStatus pager_request_finish_truncate(
        PagerObject* pager, PagerRequestRecord* request) {
    if (!pager || !request || request->state != PAGER_REQUEST_STATE_TERMINATING) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint64_t cookie = request->cookie;
    NevaStatus status = finish_termination(
        pager, request, NEVA_STATUS_STALE, NULL);
    if (status == NEVA_STATUS_OK) drain_terminal_waiters(pager, cookie);
    return status;
}

static void pager_delivery_complete(void* opaque, NevaStatus status,
                                    NevaThread* server) {
    PagerDeliveryContext* context = (PagerDeliveryContext*)opaque;
    if (!context || !context->pager || context->cookie == 0) return;
    PagerObject* pager = context->pager;
    uint64_t irq_state = spinlock_acquire_irqsave(&pager->lock);
    PagerRequestRecord* request = find_cookie_locked(pager, context->cookie);
    int fail = request && request->state == PAGER_REQUEST_STATE_ACTIVE
        && request->delivery_state == PAGER_DELIVERY_QUEUED
        && status != NEVA_STATUS_OK;
    if (request && request->state == PAGER_REQUEST_STATE_ACTIVE
        && request->delivery_state == PAGER_DELIVERY_QUEUED
        && status == NEVA_STATUS_OK) {
        request->delivery_state = PAGER_DELIVERY_ACKNOWLEDGED;
    }
    spinlock_release(&pager->lock);
    spinlock_irq_restore(irq_state);
    if (fail) {
        (void)pager_request_complete_failure(
            pager, context->cookie, delivery_terminal_status(status), server);
    }
    if (status == NEVA_STATUS_PEER_CLOSED
        || status == NEVA_STATUS_PEER_RESTARTED
        || status == NEVA_STATUS_STALE) {
#ifndef NEVA_HOST_TEST
        if (!pager_binding_is_live(pager)) {
            pager_object_retire_binding(pager, server);
        } else {
            pager_request_abort_all(pager, NEVA_STATUS_PEER_CLOSED, server);
        }
#else
        pager_request_abort_all(pager, NEVA_STATUS_PEER_CLOSED, server);
#endif
    }
    object_release(&pager->base);
    kfree(context);
}

void pager_request_abort_all(PagerObject* pager, NevaStatus terminal_status,
                             NevaThread* server) {
    if (!pager) return;
    NevaStatus status = delivery_terminal_status(terminal_status);
    for (uint32_t round = 0U; round < 4U; round++) {
        uint64_t cookies[PAGER_REQUEST_MAX_IN_FLIGHT];
        uint32_t count = 0U;
        uint64_t irq_state = spinlock_acquire_irqsave(&pager->lock);
        for (PagerRequestRecord* request = pager->requests;
             request && count < PAGER_REQUEST_MAX_IN_FLIGHT;
             request = request->next) {
            if (request->state == PAGER_REQUEST_STATE_ACTIVE) {
                cookies[count++] = request->cookie;
            }
        }
        spinlock_release(&pager->lock);
        spinlock_irq_restore(irq_state);
        if (count == 0U) break;
        for (uint32_t i = 0U; i < count; i++) {
            (void)pager_request_complete_failure(
                pager, cookies[i], status, server);
        }
    }
    pager_active_registry_maybe_prune(pager);
}

void pager_object_retire_binding(PagerObject* pager, NevaThread* server) {
    if (!pager) return;
    uint64_t irq_state = spinlock_acquire_irqsave(&pager->lock);
    if (pager->generation == 1U) {
        pager->generation = 2U;
    }
    spinlock_release(&pager->lock);
    spinlock_irq_restore(irq_state);
    pager_request_abort_all(pager, NEVA_STATUS_PEER_CLOSED, server);
#ifndef NEVA_HOST_TEST
    pager_writeback_abort_all(pager, NEVA_STATUS_PEER_CLOSED, server);
#endif
    pager_active_registry_remove(pager);
}

void pager_reap_retired_pagers(void) {
    if (__atomic_load_n(&g_active_pagers.count, __ATOMIC_ACQUIRE) == 0U) {
        return;
    }
    PagerObject* snapshot[PAGER_ACTIVE_REGISTRY_CAP];
    uint32_t count = 0U;
    uint64_t irq = spinlock_acquire_irqsave(&g_active_pagers.lock);
    for (uint32_t i = 0U; i < PAGER_ACTIVE_REGISTRY_CAP; i++) {
        if (g_active_pagers.entries[i] != NULL) {
            snapshot[count++] =
                (PagerObject*)object_acquire(&g_active_pagers.entries[i]->base);
        }
    }
    spinlock_release(&g_active_pagers.lock);
    spinlock_irq_restore(irq);

    for (uint32_t i = 0U; i < count; i++) {
        if (!pager_binding_is_live(snapshot[i])) {
            pager_object_retire_binding(snapshot[i], NULL);
        } else {
            pager_active_registry_maybe_prune(snapshot[i]);
        }
        object_release(&snapshot[i]->base);
    }
}

NevaStatus pager_request_publish(const PagerRequestSnapshot* snapshot) {
    if (!snapshot || !snapshot->pager || !snapshot->request
        || !snapshot->grant || snapshot->cookie == 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    PagerDeliveryContext* context = (PagerDeliveryContext*)kmalloc(
        sizeof(*context));
    if (!context) {
        (void)pager_request_complete_failure(
            snapshot->pager, snapshot->cookie, NEVA_STATUS_NO_MEMORY, NULL);
        return NEVA_STATUS_NO_MEMORY;
    }
    context->pager = (PagerObject*)object_acquire(&snapshot->pager->base);
    context->cookie = snapshot->cookie;

    NevaPagerFaultV1 fault = { 0 };
    uint64_t irq_state = spinlock_acquire_irqsave(&snapshot->pager->lock);
    PagerRequestRecord* request = find_cookie_locked(
        snapshot->pager, snapshot->cookie);
    NevaStatus status = NEVA_STATUS_OK;
    int delivery_claimed = 0;
    if (request != snapshot->request || request->grant != snapshot->grant
        || request->state != PAGER_REQUEST_STATE_ACTIVE) {
        status = NEVA_STATUS_STALE;
    } else if (request->delivery_state != PAGER_DELIVERY_NONE) {
        status = NEVA_STATUS_ALREADY_EXISTS;
    } else {
        request->delivery_state = PAGER_DELIVERY_QUEUED;
        delivery_claimed = 1;
        fault = (NevaPagerFaultV1){
            .magic = NEVA_PAGER_FAULT_MAGIC,
            .version = NEVA_PAGER_ABI_VERSION,
            .size = sizeof(fault),
            .request = PAGER_REQUEST_PAGE_IN,
            .access = request->access,
            .fault_cookie = request->cookie,
            .pager_id = snapshot->pager->pager_id,
            .pager_generation = snapshot->pager->generation,
            .object_id = request->object_id,
            .object_generation = request->object_generation,
            .page_index = request->page_index,
        };
    }
    spinlock_release(&snapshot->pager->lock);
    spinlock_irq_restore(irq_state);
    if (status == NEVA_STATUS_OK) {
#ifndef NEVA_HOST_TEST
        pager_active_registry_add(snapshot->pager);
#endif
        status = service_port_enqueue_pager_fault(
            snapshot->pager->service_port,
            snapshot->pager->service_port_generation, &fault,
            &snapshot->grant->base, pager_delivery_complete, context);
    }
    if (status != NEVA_STATUS_OK) {
        if (!delivery_claimed) {
            object_release(&context->pager->base);
            kfree(context);
        } else {
            pager_delivery_complete(context, status, NULL);
        }
    }
    return status;
}

static int terminal_status_allowed(NevaStatus status) {
    return status == NEVA_STATUS_IO || status == NEVA_STATUS_PEER_CLOSED
        || status == NEVA_STATUS_STALE || status == NEVA_STATUS_CANCELLED
        || status == NEVA_STATUS_NO_MEMORY;
}

static NevaStatus finish_termination(PagerObject* pager,
                                     PagerRequestRecord* request,
                                     NevaStatus terminal_status,
                                     NevaThread* mapped_thread) {
    uint64_t cookie = request->cookie;
    FrameGrant* grant = request->grant;
    (void)service_port_cancel_pager_fault(pager->service_port, cookie);
    NevaThread* retained_mapped_thread = NULL;
    if (!mapped_thread) {
        uint32_t mapped_process_id = frame_grant_mapped_process_id(grant);
        if (mapped_process_id != 0) {
            retained_mapped_thread = scheduler_find_by_pid(mapped_process_id);
            mapped_thread = retained_mapped_thread;
        }
    }
    NevaStatus status = frame_grant_revoke(
        grant, mapped_thread, terminal_status);
    if (retained_mapped_thread) {
        scheduler_thread_release(retained_mapped_thread);
    }
    int grant_terminal = frame_grant_is_terminal(grant);
    uint64_t pager_irq_state = spinlock_acquire_irqsave(&pager->lock);
    if (find_cookie_locked(pager, cookie) != request
        || request->state != PAGER_REQUEST_STATE_TERMINATING) {
        status = NEVA_STATUS_STALE;
    } else if (status == NEVA_STATUS_OK || grant_terminal) {
        request->terminal_status = terminal_status;
        __atomic_store_n(&request->state, PAGER_REQUEST_STATE_TERMINAL,
                         __ATOMIC_RELEASE);
        if (pager->in_flight_requests > 0) pager->in_flight_requests--;
        if (request->snapshot_refs == 0) {
            (void)detach_request_locked(pager, request);
        }
    } else {
        request->state = PAGER_REQUEST_STATE_ACTIVE;
    }
    int removed = request->state == PAGER_REQUEST_STATE_TERMINAL
        && request->snapshot_refs == 0
        && find_cookie_locked(pager, cookie) != request;
    spinlock_release(&pager->lock);
    spinlock_irq_restore(pager_irq_state);
#ifndef NEVA_HOST_TEST
    arch_cpu_send_event();
#endif
    if (removed) release_request(request);
    pager_active_registry_maybe_prune(pager);
    return status;
}

static uint64_t supplied_pte_flags(const VmArea* area) {
    if (!area) return 0;
    if ((area->prot & VM_PROT_EXEC) != 0) {
        return PTE_USER_VM_OBJECT_RX;
    }
    return PTE_USER_VM_OBJECT_RO;
}

static int supply_waiter_matches(const PagerRequestWaiter* waiter,
                                 const PagerRequestRecord* request,
                                 const VmArea* area) {
    if (!waiter || !request || !area || !waiter->linked
        || waiter->request != request || area->kind != VM_AREA_VM_OBJECT
        || area->object != request->object
        || waiter->virtual_page < area->start
        || waiter->virtual_page >= area->end
        || (area->prot & VM_PROT_READ) == 0) {
        return 0;
    }
    if (waiter->access == PAGER_ACCESS_WRITE
        && (area->prot & VM_PROT_WRITE) == 0) {
        return 0;
    }
    if (waiter->access == PAGER_ACCESS_EXECUTE
        && (area->prot & VM_PROT_EXEC) == 0) {
        return 0;
    }
    uint64_t delta = waiter->virtual_page - area->start;
    return delta <= UINT64_MAX - area->backing_offset
        && waiter->object_generation == request->object_generation
        && waiter->page_index == request->page_index
        && (area->backing_offset + delta) / USER_PAGE_SIZE
               == request->page_index;
}

static void supply_waiters_release(PagerRequestWaiter** waiters,
                                   uint32_t waiter_count) {
    for (uint32_t index = 0; index < waiter_count; index++) {
        pager_request_waiter_unpin(waiters[index]);
    }
}

static void supply_mappings_rollback(PagerRequestWaiter** mapped,
                                     uint32_t mapped_count,
                                     VmObject* object,
                                     uintptr_t physical_address) {
    while (mapped_count > 0) {
        PagerRequestWaiter* waiter = mapped[--mapped_count];
        AddressSpace* as = waiter->address_space;
        uint64_t vm_irq_state = vm_address_lock(&as->vm);
        const VmArea* area = vm_area_find(&as->vm.areas, waiter->virtual_page);
        if (area && area->kind == VM_AREA_VM_OBJECT && area->object == object
            && mmu_get_physical(as, waiter->virtual_page) == physical_address) {
            (void)mmu_unmap_page(as, waiter->virtual_page);
            mmu_prune_empty_user_tables(
                as, waiter->virtual_page,
                waiter->virtual_page + USER_PAGE_SIZE);
        }
        vm_address_unlock(&as->vm, vm_irq_state);
    }
}

NevaStatus pager_request_complete_supply(
        PagerObject* pager, uint64_t cookie, FrameGrant* supplied_grant,
        uint64_t valid_bytes, NevaThread* mapped_thread) {
    if (!pager || cookie == 0 || !supplied_grant || !mapped_thread
        || valid_bytes > USER_PAGE_SIZE) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    VmObjectResidentPage* resident = (VmObjectResidentPage*)kmalloc(
        sizeof(*resident));
    if (!resident) return NEVA_STATUS_NO_MEMORY;

    PagerRequestWaiter* waiters[PAGER_REQUEST_MAX_WAITERS] = { 0 };
    PagerRequestWaiter* mapped[PAGER_REQUEST_MAX_WAITERS] = { 0 };
    uint32_t waiter_count = 0;
    uint64_t pager_irq_state = spinlock_acquire_irqsave(&pager->lock);
    PagerRequestRecord* request = find_cookie_locked(pager, cookie);
    NevaStatus status = NEVA_STATUS_OK;
    if (!request || request->state != PAGER_REQUEST_STATE_ACTIVE) {
        status = NEVA_STATUS_STALE;
    } else if (request->grant != supplied_grant
               || supplied_grant->pager != pager
               || supplied_grant->vm_object != request->object) {
        status = NEVA_STATUS_BAD_HANDLE;
    } else if (request->object_generation != request->object->generation
               || supplied_grant->object_generation
                      != request->object_generation
               || supplied_grant->page_index != request->page_index) {
        status = NEVA_STATUS_STALE;
    } else if (valid_bytes != USER_PAGE_SIZE
               && request->page_index + 1U
                      != request->object->size_bytes / USER_PAGE_SIZE) {
        status = NEVA_STATUS_IO;
    } else {
        for (PagerRequestWaiter* waiter = request->wait_head;
             waiter; waiter = waiter->next) {
            if (waiter_count >= PAGER_REQUEST_MAX_WAITERS
                || pager_request_waiter_pin(waiter) != NEVA_STATUS_OK) {
                status = NEVA_STATUS_LIMIT_REACHED;
                break;
            }
            waiters[waiter_count++] = waiter;
        }
    }
    if (status == NEVA_STATUS_OK) request->state = PAGER_REQUEST_STATE_TERMINATING;
    spinlock_release(&pager->lock);
    spinlock_irq_restore(pager_irq_state);
    if (status != NEVA_STATUS_OK) {
        supply_waiters_release(waiters, waiter_count);
        kfree(resident);
        return status;
    }

    (void)service_port_cancel_pager_fault(pager->service_port, cookie);
    uintptr_t physical_address = 0;
    status = frame_grant_take_frame(
        supplied_grant, mapped_thread, &physical_address);
    if (status != NEVA_STATUS_OK) {
        pager_irq_state = spinlock_acquire_irqsave(&pager->lock);
        if (find_cookie_locked(pager, cookie) == request
            && request->state == PAGER_REQUEST_STATE_TERMINATING) {
            request->state = PAGER_REQUEST_STATE_ACTIVE;
        }
        spinlock_release(&pager->lock);
        spinlock_irq_restore(pager_irq_state);
        supply_waiters_release(waiters, waiter_count);
        kfree(resident);
        return status;
    }
    uint8_t* bytes = physical_to_kernel(physical_address);
    for (uint64_t offset = valid_bytes; offset < USER_PAGE_SIZE; offset++) {
        bytes[offset] = 0;
    }
    if ((request->object->flags & VM_OBJECT_FLAG_EXECUTABLE) != 0) {
        mmu_sync_instruction_page(physical_address);
        resident->icache_synced = 1;
    }

    uint32_t mapped_count = 0;
    for (uint32_t index = 0; index < waiter_count; index++) {
        PagerRequestWaiter* waiter = waiters[index];
        pager_irq_state = spinlock_acquire_irqsave(&pager->lock);
        int active = find_cookie_locked(pager, cookie) == request
            && request->state == PAGER_REQUEST_STATE_TERMINATING
            && waiter->linked;
        if (active) {
            AddressSpace* as = waiter->address_space;
            uint64_t vm_irq_state = vm_address_lock(&as->vm);
            const VmArea* area = vm_area_find(
                &as->vm.areas, waiter->virtual_page);
            if (supply_waiter_matches(waiter, request, area)
                && mmu_get_physical(as, waiter->virtual_page) == 0
                && vm_retained_find(&as->vm, waiter->virtual_page) == 0) {
                if (mmu_prepare_user_tables(
                        as, waiter->virtual_page,
                        waiter->virtual_page + USER_PAGE_SIZE) < 0
                    || mmu_map_page(
                           as, waiter->virtual_page, physical_address,
                           supplied_pte_flags(area)) < 0) {
                    status = NEVA_STATUS_NO_MEMORY;
                } else {
                    mapped[mapped_count++] = waiter;
                }
            }
            vm_address_unlock(&as->vm, vm_irq_state);
        }
        spinlock_release(&pager->lock);
        spinlock_irq_restore(pager_irq_state);
        if (status != NEVA_STATUS_OK) break;
    }

#define PAGER_SUPPLY_FAULT_AROUND_PAGES 16U

    if (status == NEVA_STATUS_OK) {
        resident->physical_address = physical_address;
        resident->object_generation = request->object_generation;
        resident->page_index = request->page_index;
        status = vm_object_resident_commit_owned(request->object, resident);
    }
    if (status == NEVA_STATUS_OK) {
        for (uint32_t index = 0; index < mapped_count; index++) {
            PagerRequestWaiter* waiter = mapped[index];
            uint64_t object_irq_state = spinlock_acquire_irqsave(
                &request->object->lock);
            uint64_t vm_irq_state = vm_address_lock(
                &waiter->address_space->vm);
            const VmArea* area = vm_area_find(
                &waiter->address_space->vm.areas, waiter->virtual_page);
            if (supply_waiter_matches(waiter, request, area)
                && (area->prot & VM_PROT_WRITE) == 0
                && request->object->generation == request->object_generation) {
                uint64_t pte_flags = supplied_pte_flags(area);
                int need_icache_sync = (pte_flags == PTE_USER_VM_OBJECT_RX);
                int has_retained = waiter->address_space->vm.retained_count != 0U;
                uintptr_t pmd_end =
                    ((waiter->virtual_page >> MMU_PMD_SHIFT) + 1ULL)
                    << MMU_PMD_SHIFT;
                uint64_t object_pages = request->object->size_bytes
                    / USER_PAGE_SIZE;
                for (uint64_t step = 1U; step < PAGER_SUPPLY_FAULT_AROUND_PAGES;
                     step++) {
                    uint64_t next_page = request->page_index + step;
                    uintptr_t next_va = waiter->virtual_page
                        + (uintptr_t)(step * USER_PAGE_SIZE);
                    if (next_page >= object_pages || next_va >= area->end
                        || next_va < waiter->virtual_page) {
                        break;
                    }
                    VmObjectResidentPage* neighbor =
                        vm_object_resident_find_locked(
                            request->object, request->object_generation,
                            next_page);
                    if (!neighbor) break;
                    if (mmu_get_physical(waiter->address_space, next_va) != 0
                        || (has_retained
                            && vm_retained_find(
                                   &waiter->address_space->vm, next_va) != 0)) {
                        continue;
                    }
                    if (next_va >= pmd_end) {
                        if (mmu_prepare_user_tables(
                                waiter->address_space, next_va,
                                next_va + USER_PAGE_SIZE) < 0) {
                            mmu_prune_empty_user_tables(
                                waiter->address_space, next_va,
                                next_va + USER_PAGE_SIZE);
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
                            waiter->address_space, next_va,
                            neighbor->physical_address, pte_flags) < 0) {
                        mmu_prune_empty_user_tables(
                            waiter->address_space, next_va,
                            next_va + USER_PAGE_SIZE);
                        break;
                    }
                }
            }
            vm_address_unlock(&waiter->address_space->vm, vm_irq_state);
            spinlock_release(&request->object->lock);
            spinlock_irq_restore(object_irq_state);
        }
    }
    if (status != NEVA_STATUS_OK) {
        supply_mappings_rollback(
            mapped, mapped_count, request->object, physical_address);
        (void)pmm_frame_release(physical_address);
        kfree(resident);
    }

    PagerRequestRecord* release = NULL;
    pager_irq_state = spinlock_acquire_irqsave(&pager->lock);
    if (find_cookie_locked(pager, cookie) != request
        || request->state != PAGER_REQUEST_STATE_TERMINATING) {
        status = NEVA_STATUS_STALE;
    } else {
        request->terminal_status = status;
        __atomic_store_n(&request->state, PAGER_REQUEST_STATE_TERMINAL,
                         __ATOMIC_RELEASE);
        if (pager->in_flight_requests > 0) pager->in_flight_requests--;
        if (request->snapshot_refs == 0
            && detach_request_locked(pager, request)) {
            release = request;
        }
    }
    spinlock_release(&pager->lock);
    spinlock_irq_restore(pager_irq_state);
#ifndef NEVA_HOST_TEST
    arch_cpu_send_event();
#endif
    if (release) release_request(release);
    drain_terminal_waiters(pager, cookie);
    supply_waiters_release(waiters, waiter_count);
    pager_active_registry_maybe_prune(pager);
    return status;
}

NevaStatus pager_request_fail(PagerObject* pager, uint64_t cookie,
                              NevaStatus terminal_status,
                              NevaThread* mapped_thread) {
    if (!pager || cookie == 0 || !terminal_status_allowed(terminal_status)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint64_t pager_irq_state = spinlock_acquire_irqsave(&pager->lock);
    PagerRequestRecord* request = find_cookie_locked(pager, cookie);
    if (!request || request->state != PAGER_REQUEST_STATE_ACTIVE) {
        spinlock_release(&pager->lock);
        spinlock_irq_restore(pager_irq_state);
        return NEVA_STATUS_STALE;
    }
    request->state = PAGER_REQUEST_STATE_TERMINATING;
    spinlock_release(&pager->lock);
    spinlock_irq_restore(pager_irq_state);
    return finish_termination(
        pager, request, terminal_status, mapped_thread);
}

NevaStatus pager_request_complete_failure(
        PagerObject* pager, uint64_t cookie,
        NevaStatus terminal_status, NevaThread* mapped_thread) {
    NevaStatus status = pager_request_fail(
        pager, cookie, terminal_status, mapped_thread);
    if (status == NEVA_STATUS_OK) {
        drain_terminal_waiters(pager, cookie);
    }
    return status;
}

static NevaStatus waiter_enqueue(
        const PagerRequestSnapshot* snapshot, NevaThread* thread,
        AddressSpace* address_space, uintptr_t virtual_page,
        PagerAccess access, int block, PagerRequestWaiter** waiter_out) {
    if (!snapshot || !snapshot->pager || !snapshot->request
        || snapshot->cookie == 0 || !thread || !address_space || !waiter_out
        || *waiter_out || thread->address_space != address_space
        || virtual_page >= USER_STACK_TOP
        || (virtual_page & (USER_PAGE_SIZE - 1U)) != 0
        || (access != PAGER_ACCESS_READ && access != PAGER_ACCESS_WRITE
            && access != PAGER_ACCESS_EXECUTE)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    PagerRequestWaiter* waiter = (PagerRequestWaiter*)kmalloc(
        sizeof(PagerRequestWaiter));
    if (!waiter) return NEVA_STATUS_NO_MEMORY;
    NevaStatus status = vm_address_pin(&address_space->vm);
    if (status != NEVA_STATUS_OK) {
        kfree(waiter);
        return status;
    }
    status = scheduler_thread_acquire(thread);
    if (status != NEVA_STATUS_OK) {
        vm_address_unpin(&address_space->vm);
        kfree(waiter);
        return status;
    }

    PagerObject* pager = snapshot->pager;
    uint64_t irq_state = spinlock_acquire_irqsave(&pager->lock);
    PagerRequestRecord* request = find_cookie_locked(pager, snapshot->cookie);
    if (request != snapshot->request || snapshot->grant != request->grant
        || request->state != PAGER_REQUEST_STATE_ACTIVE) {
        status = NEVA_STATUS_STALE;
    } else if (!access_allowed(request->object, access)) {
        status = NEVA_STATUS_ACCESS_DENIED;
    } else if (request->waiter_count >= PAGER_REQUEST_MAX_WAITERS
               || request->snapshot_refs == UINT32_MAX) {
        status = NEVA_STATUS_LIMIT_REACHED;
    } else {
        for (PagerRequestWaiter* existing = request->wait_head;
             existing; existing = existing->next) {
            if (existing->thread == thread) {
                status = NEVA_STATUS_ALREADY_EXISTS;
                break;
            }
        }
    }
    if (status == NEVA_STATUS_OK) {
        spinlock_init(&waiter->lifetime_lock);
        waiter->pager = pager;
        waiter->request = request;
        waiter->thread = thread;
        waiter->address_space = address_space;
        waiter->virtual_page = virtual_page;
        waiter->object_generation = request->object_generation;
        waiter->page_index = request->page_index;
        waiter->access = access;
        waiter->references = 1;
        request->snapshot_refs++;
        waiter_link_locked(request, waiter);
        if (block) status = scheduler_pager_wait_begin(waiter);
        if (status == NEVA_STATUS_OK) {
            *waiter_out = waiter;
        } else {
            (void)waiter_unlink_locked(request, waiter);
            request->snapshot_refs--;
        }
    }
    spinlock_release(&pager->lock);
    spinlock_irq_restore(irq_state);
    if (status != NEVA_STATUS_OK) {
        scheduler_thread_release(thread);
        vm_address_unpin(&address_space->vm);
        kfree(waiter);
    }
    return status;
}

NevaStatus pager_request_waiter_enqueue(
        const PagerRequestSnapshot* snapshot, NevaThread* thread,
        AddressSpace* address_space, uintptr_t virtual_page,
        PagerAccess access, PagerRequestWaiter** waiter_out) {
    return waiter_enqueue(snapshot, thread, address_space, virtual_page,
                          access, 0, waiter_out);
}

NevaStatus pager_request_waiter_enqueue_blocked(
        const PagerRequestSnapshot* snapshot, NevaThread* thread,
        AddressSpace* address_space, uintptr_t virtual_page,
        PagerAccess access, PagerRequestWaiter** waiter_out) {
    return waiter_enqueue(snapshot, thread, address_space, virtual_page,
                          access, 1, waiter_out);
}

NevaStatus pager_request_admit_blocked(
        PagerRequestSnapshot* snapshot, NevaThread* thread,
        AddressSpace* address_space, uintptr_t virtual_page,
        PagerAccess access, int* blocked_out) {
    if (!snapshot || !snapshot->pager || !snapshot->request
        || !snapshot->grant || snapshot->cookie == 0 || !thread
        || !address_space || !blocked_out || *blocked_out) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }

    PagerRequestWaiter* waiter = NULL;
    NevaStatus status = pager_request_waiter_enqueue_blocked(
        snapshot, thread, address_space, virtual_page, access, &waiter);
    if (status != NEVA_STATUS_OK) {
        if (snapshot->created) {
            (void)pager_request_complete_failure(
                snapshot->pager, snapshot->cookie,
                NEVA_STATUS_CANCELLED, NULL);
        }
        pager_request_snapshot_release(snapshot);
        return status;
    }

    NevaStatus delivery_status = snapshot->created
        ? pager_request_publish(snapshot) : NEVA_STATUS_OK;
    int must_switch = scheduler_commit_current_block(thread);
    if (delivery_status != NEVA_STATUS_OK && must_switch) {
        scheduler_cancel_current_block(thread);
        pager_request_snapshot_release(snapshot);
        return delivery_status;
    }
    pager_request_snapshot_release(snapshot);
    *blocked_out = must_switch;
    return NEVA_STATUS_OK;
}

static NevaStatus waiter_cancel(PagerRequestWaiter* waiter,
                                NevaThread* mapped_thread) {
    if (!waiter || !waiter->pager || !waiter->request) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    PagerObject* pager = waiter->pager;
    uint64_t irq_state = spinlock_acquire_irqsave(&pager->lock);
    PagerRequestRecord* request = find_cookie_locked(
        pager, waiter->request->cookie);
    NevaStatus status = request == waiter->request
            && waiter_unlink_locked(request, waiter)
        ? NEVA_STATUS_OK : NEVA_STATUS_STALE;
    int terminate = status == NEVA_STATUS_OK
        && request->state == PAGER_REQUEST_STATE_ACTIVE
        && request->waiter_count == 0;
    if (terminate) {
        request->state = PAGER_REQUEST_STATE_TERMINATING;
    }
    spinlock_release(&pager->lock);
    spinlock_irq_restore(irq_state);
    NevaStatus terminal_status = terminate
        ? finish_termination(pager, request, NEVA_STATUS_CANCELLED,
                             mapped_thread)
        : status;
    if (status == NEVA_STATUS_OK) pager_request_waiter_unpin(waiter);
    return terminal_status;
}

NevaStatus pager_request_waiter_take(PagerObject* pager, uint64_t cookie,
                                     PagerRequestWaiter** waiter_out) {
    if (!pager || cookie == 0 || !waiter_out || *waiter_out) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint64_t irq_state = spinlock_acquire_irqsave(&pager->lock);
    PagerRequestRecord* request = find_cookie_locked(pager, cookie);
    NevaStatus status = NEVA_STATUS_OK;
    if (!request || request->state != PAGER_REQUEST_STATE_TERMINAL) {
        status = NEVA_STATUS_STALE;
    } else if (!request->wait_head) {
        status = NEVA_STATUS_NOT_FOUND;
    } else {
        PagerRequestWaiter* waiter = request->wait_head;
        (void)waiter_unlink_locked(request, waiter);
        waiter->completion_status = request->terminal_status;
        *waiter_out = waiter;
    }
    spinlock_release(&pager->lock);
    spinlock_irq_restore(irq_state);
    return status;
}

static NevaStatus waiter_complete(PagerRequestWaiter* waiter) {
    if (!waiter) return NEVA_STATUS_INVALID_ARGUMENT;
    if (waiter->linked) return NEVA_STATUS_BUSY;
    pager_request_waiter_unpin(waiter);
    return NEVA_STATUS_OK;
}

NevaStatus pager_request_waiter_wake(PagerRequestWaiter* waiter) {
    if (!waiter || waiter->linked) return NEVA_STATUS_INVALID_ARGUMENT;
    NevaStatus status = scheduler_pager_wait_complete(
        waiter, waiter->completion_status);
    NevaStatus release_status = waiter_complete(waiter);
    return status == NEVA_STATUS_OK ? release_status : status;
}

NevaStatus pager_request_waiter_finish_scheduler_cancel(
        PagerRequestWaiter* waiter, NevaThread* mapped_thread) {
    if (!waiter) return NEVA_STATUS_INVALID_ARGUMENT;
    pager_dependency_release(waiter->thread);
    NevaStatus status = waiter_cancel(waiter, mapped_thread);
    // Drop the SchedulerWaitRecord owner transferred by pager_wait_state_cancel.
    pager_request_waiter_unpin(waiter);
    return status;
}
