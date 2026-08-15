#pragma once

#include <stdint.h>

#include "system.h"

typedef enum {
    AUDIT_METRIC_MINOR_FAULT,
    AUDIT_METRIC_COW_FAULT,
    AUDIT_METRIC_PAGER_FAULT,
    AUDIT_METRIC_QUOTA_REJECT,
    AUDIT_METRIC_PAGER_CACHE_HIT,
    AUDIT_METRIC_PAGER_CACHE_MISS,
    AUDIT_METRIC_PAGER_CACHE_EVICTION,
    AUDIT_METRIC_PAGER_WRITEBACK_STARTED,
    AUDIT_METRIC_PAGER_WRITEBACK_COMPLETED,
    AUDIT_METRIC_PAGER_WRITEBACK_FAILED,
    AUDIT_METRIC_EVENT_WAKE_SIGNALED,
    AUDIT_METRIC_EVENT_WAKE_COMPLETED,
    AUDIT_METRIC_EVENT_WAKE_TIMED_OUT,
    AUDIT_METRIC_EVENT_WAKE_INTERRUPTED,
    AUDIT_METRIC_EVENT_WAKE_REVOKED,
    AUDIT_METRIC_COUNT,
} AuditMetric;

#ifdef NEVA_HOST_TEST
static inline void audit_metric_add(AuditMetric metric, uint64_t amount) {
    (void)metric;
    (void)amount;
}
static inline void audit_metric_resident_add(uint64_t pages) { (void)pages; }
static inline void audit_metric_resident_release(uint64_t pages) { (void)pages; }
static inline void audit_metric_commit_add(uint64_t pages) { (void)pages; }
static inline void audit_metric_commit_release(uint64_t pages) { (void)pages; }
static inline void audit_metrics_snapshot(NevaItemCDiagnosticsV1* output) {
    (void)output;
}
#else
void audit_metric_add(AuditMetric metric, uint64_t amount);
void audit_metric_resident_add(uint64_t pages);
void audit_metric_resident_release(uint64_t pages);
void audit_metric_commit_add(uint64_t pages);
void audit_metric_commit_release(uint64_t pages);
void audit_metrics_snapshot(NevaItemCDiagnosticsV1* output);
#endif
