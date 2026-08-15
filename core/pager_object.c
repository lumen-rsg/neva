#include "pager_object.h"

#include <stddef.h>

#include "handle.h"
#include "user_access.h"
#ifndef NEVA_HOST_TEST
#include "audit_metrics.h"
#endif

extern void* kmalloc(size_t size);
extern void kfree(void* pointer);

static SpinLock g_pager_identity_lock = { 0 };
static uint64_t g_next_pager_id = 1;

static void pager_object_destroy(NevaObject* base) {
    PagerObject* pager = (PagerObject*)base;
    object_release(pager->service_port);
    object_release(pager->service_domain);
    kfree(pager);
}

void pager_object_get_info(PagerObject* pager, NevaPagerInfoV1* info) {
    if (!pager || !info) return;
    uint64_t irq_state = spinlock_acquire_irqsave(&pager->lock);
    *info = (NevaPagerInfoV1){
        .magic = NEVA_PAGER_INFO_MAGIC,
        .version = NEVA_PAGER_ABI_VERSION,
        .size = sizeof(*info),
        .pager_id = pager->pager_id,
        .generation = pager->generation,
        .cache_limit_pages = pager->cache_limit_pages,
        .resident_pages = pager->resident_pages,
        .in_flight_requests = pager->in_flight_requests,
    };
    spinlock_release(&pager->lock);
    spinlock_irq_restore(irq_state);
}

void pager_object_get_stats(PagerObject* pager, NevaPagerStatsV1* stats) {
    if (!pager || !stats) return;
    uint64_t irq_state = spinlock_acquire_irqsave(&pager->lock);
    *stats = (NevaPagerStatsV1){
        .magic = NEVA_PAGER_STATS_MAGIC,
        .version = NEVA_PAGER_ABI_VERSION,
        .size = sizeof(*stats),
        .pager_id = pager->pager_id,
        .generation = pager->generation,
        .cache_hits = pager->cache_hits,
        .cache_misses = pager->cache_misses,
        .cache_evictions = pager->cache_evictions,
        .recursion_rejects = pager->recursion_rejects,
    };
    spinlock_release(&pager->lock);
    spinlock_irq_restore(irq_state);
}

void pager_object_record_cache_hit(PagerObject* pager) {
    if (!pager) return;
    uint64_t irq_state = spinlock_acquire_irqsave(&pager->lock);
    if (pager->cache_hits != UINT64_MAX) pager->cache_hits++;
    spinlock_release(&pager->lock);
    spinlock_irq_restore(irq_state);
#ifndef NEVA_HOST_TEST
    audit_metric_add(AUDIT_METRIC_PAGER_CACHE_HIT, 1);
#endif
}

void pager_object_record_cache_miss(PagerObject* pager) {
    if (!pager) return;
    uint64_t irq_state = spinlock_acquire_irqsave(&pager->lock);
    if (pager->cache_misses != UINT64_MAX) pager->cache_misses++;
    spinlock_release(&pager->lock);
    spinlock_irq_restore(irq_state);
#ifndef NEVA_HOST_TEST
    audit_metric_add(AUDIT_METRIC_PAGER_CACHE_MISS, 1);
#endif
}

static uint64_t pager_object_rpc(NevaObject* base,
                                 const NevaMessage* message) {
    if (!base || !message || !message->caller) {
        return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (message->arg2 != 0) {
        return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (message->method == PAGER_RPC_QUERY) {
        if (message->arg1 != sizeof(NevaPagerInfoV1)) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaPagerInfoV1 info;
        pager_object_get_info((PagerObject*)base, &info);
        return copy_to_rpc(message, (uintptr_t)message->arg0,
                           &info, sizeof(info)) == 0
            ? NEVA_STATUS_OK : (uint64_t)(int64_t)NEVA_STATUS_FAULT;
    }
    if (message->method == PAGER_RPC_QUERY_STATS) {
        if (message->arg1 != sizeof(NevaPagerStatsV1)) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaPagerStatsV1 stats;
        pager_object_get_stats((PagerObject*)base, &stats);
        return copy_to_rpc(message, (uintptr_t)message->arg0,
                           &stats, sizeof(stats)) == 0
            ? NEVA_STATUS_OK : (uint64_t)(int64_t)NEVA_STATUS_FAULT;
    }
    return (uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED;
}

static const INevaObjectVTable pager_object_vtable = {
    .destroy = pager_object_destroy,
    .get_type = NULL,
    .rpc = pager_object_rpc,
};

NevaStatus pager_object_validate_create(uint64_t cache_limit_pages,
                                        uint32_t flags) {
    if (cache_limit_pages == 0
        || cache_limit_pages > NEVA_PAGER_MAX_CACHE_PAGES
        || flags != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    return NEVA_STATUS_OK;
}

PagerObject* pager_object_create(NevaObject* service_port,
                                 NevaObject* service_domain,
                                 uint32_t service_port_generation,
                                 uint64_t cache_limit_pages) {
    if (!service_port || service_port->type != NEVA_OBJECT_SERVICE_PORT
        || !service_domain
        || service_domain->type != NEVA_OBJECT_SERVICE_DOMAIN
        || service_port_generation == 0
        || pager_object_validate_create(cache_limit_pages, 0)
               != NEVA_STATUS_OK) {
        return NULL;
    }
    PagerObject* pager = (PagerObject*)kmalloc(sizeof(PagerObject));
    if (!pager) return NULL;

    uint64_t irq_state = spinlock_acquire_irqsave(&g_pager_identity_lock);
    uint64_t pager_id = g_next_pager_id;
    if (g_next_pager_id != 0) g_next_pager_id++;
    spinlock_release(&g_pager_identity_lock);
    spinlock_irq_restore(irq_state);
    if (pager_id == 0) {
        kfree(pager);
        return NULL;
    }

    object_init_typed(&pager->base, &pager_object_vtable, NEVA_OBJECT_PAGER);
    pager->service_port = object_acquire(service_port);
    pager->service_domain = object_acquire(service_domain);
    pager->pager_id = pager_id;
    pager->generation = 1;
    pager->cache_limit_pages = cache_limit_pages;
    pager->next_writeback_id = 1;
    pager->service_port_generation = service_port_generation;
    return pager;
}
