#pragma once

#include <stdint.h>

#include "object.h"
#include "pager.h"
#include "spinlock.h"

struct PagerRequestRecord;
struct PagerWritebackRecord;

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
    uint64_t recursion_rejects;
    uint64_t next_writeback_id;
    struct PagerRequestRecord* requests;
    struct PagerWritebackRecord* writebacks;
    uint32_t service_port_generation;
} PagerObject;

NevaStatus pager_object_validate_create(uint64_t cache_limit_pages,
                                        uint32_t flags);
PagerObject* pager_object_create(NevaObject* service_port,
                                 NevaObject* service_domain,
                                 uint32_t service_port_generation,
                                 uint64_t cache_limit_pages);
void pager_object_get_info(PagerObject* pager, NevaPagerInfoV1* info);
