#pragma once

#include <stdint.h>

#include "object.h"
#include "pager.h"
#include "spinlock.h"
#ifndef NEVA_HOST_TEST
#include "audit_metrics.h"
#endif

struct PagerRequestRecord;
struct PagerWritebackRecord;
struct VmObjectResidentPage;

typedef struct PagerObject {
    NevaObject base;
    SpinLock lock;
    NevaObject* service_port;
    NevaObject* service_domain;
    uint64_t pager_id;
    uint64_t generation;
    uint64_t cache_limit_pages;
    uint64_t resident_pages;
    uint64_t in_flight_requests;
    uint64_t cache_hits;
    uint64_t cache_misses;
    uint64_t cache_evictions;
    uint64_t recursion_rejects;
    uint64_t next_writeback_id;
    struct PagerRequestRecord* requests;
    struct PagerWritebackRecord* writebacks;
    struct VmObjectResidentPage* lru_head;
    struct VmObjectResidentPage* lru_tail;
    uint32_t service_port_generation;
} PagerObject;

NevaStatus pager_object_validate_create(uint64_t cache_limit_pages,
                                        uint32_t flags);
PagerObject* pager_object_create(NevaObject* service_port,
                                 NevaObject* service_domain,
                                 uint32_t service_port_generation,
                                 uint64_t cache_limit_pages);
void pager_object_get_info(PagerObject* pager, NevaPagerInfoV1* info);
void pager_object_get_stats(PagerObject* pager, NevaPagerStatsV1* stats);
void pager_object_record_cache_hit(PagerObject* pager);
void pager_object_record_cache_miss(PagerObject* pager);
// The caller holds pager->lock while updating an eviction transaction.
static inline void pager_object_record_evictions_locked(
        PagerObject* pager, uint64_t pages) {
    if (!pager || pages == 0) return;
    pager->cache_evictions = UINT64_MAX - pager->cache_evictions < pages
        ? UINT64_MAX : pager->cache_evictions + pages;
#ifndef NEVA_HOST_TEST
    audit_metric_add(AUDIT_METRIC_PAGER_CACHE_EVICTION, pages);
#endif
}
