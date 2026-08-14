#include "pager_request.h"

#include <stddef.h>

#include "frame_grant.h"
#include "handle.h"
#include "pager_object.h"
#include "thread.h"
#include "vm_object.h"

extern void* kmalloc(size_t size);
extern void kfree(void* pointer);

static SpinLock g_pager_cookie_lock = { 0 };
static uint64_t g_next_pager_cookie = 1;

static uint64_t allocate_cookie(void) {
    uint64_t irq_state = spinlock_acquire_irqsave(&g_pager_cookie_lock);
    uint64_t cookie = g_next_pager_cookie;
    if (g_next_pager_cookie != 0) g_next_pager_cookie++;
    spinlock_release(&g_pager_cookie_lock);
    spinlock_irq_restore(irq_state);
    return cookie;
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

    PagerRequestRecord* candidate = (PagerRequestRecord*)kmalloc(
        sizeof(PagerRequestRecord));
    if (!candidate) return NEVA_STATUS_NO_MEMORY;
    candidate->object = (VmObject*)object_acquire(&object->base);
    candidate->cookie = allocate_cookie();
    if (candidate->cookie == 0) {
        release_request(candidate);
        return NEVA_STATUS_LIMIT_REACHED;
    }

    uint64_t object_irq_state = spinlock_acquire_irqsave(&object->lock);
    uint64_t pager_irq_state = spinlock_acquire_irqsave(&pager->lock);
    NevaStatus status = NEVA_STATUS_OK;
    if (object->pager != pager || object->pager_id != pager->pager_id) {
        status = NEVA_STATUS_BAD_HANDLE;
    } else if (object->pager_generation != pager->generation
               || page_index >= object->size_bytes / USER_PAGE_SIZE) {
        status = NEVA_STATUS_STALE;
    }
    PagerRequestRecord* existing = status == NEVA_STATUS_OK
        ? find_key_locked(pager, object->object_id, object->generation,
                          page_index)
        : NULL;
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
        uint64_t limit = pager->cache_limit_pages;
        if (limit > PAGER_REQUEST_MAX_IN_FLIGHT) {
            limit = PAGER_REQUEST_MAX_IN_FLIGHT;
        }
        if (pager->in_flight_requests >= limit) {
            status = NEVA_STATUS_QUOTA_EXCEEDED;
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

static int terminal_status_allowed(NevaStatus status) {
    return status == NEVA_STATUS_IO || status == NEVA_STATUS_PEER_CLOSED
        || status == NEVA_STATUS_STALE || status == NEVA_STATUS_CANCELLED
        || status == NEVA_STATUS_NO_MEMORY;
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
    FrameGrant* grant = request->grant;
    spinlock_release(&pager->lock);
    spinlock_irq_restore(pager_irq_state);

    NevaStatus status = frame_grant_revoke(
        grant, mapped_thread, terminal_status);
    int grant_terminal = frame_grant_is_terminal(grant);
    pager_irq_state = spinlock_acquire_irqsave(&pager->lock);
    if (find_cookie_locked(pager, cookie) != request
        || request->state != PAGER_REQUEST_STATE_TERMINATING) {
        status = NEVA_STATUS_STALE;
    } else if (status == NEVA_STATUS_OK || grant_terminal) {
        request->state = PAGER_REQUEST_STATE_TERMINAL;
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
    if (removed) release_request(request);
    return status;
}
