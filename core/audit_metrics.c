#include "audit_metrics.h"

#include <stddef.h>

#include "spinlock.h"

static uint64_t g_metrics[AUDIT_METRIC_COUNT];
static uint64_t g_resident_pages;
static uint64_t g_committed_private_pages;
static SpinLock g_metrics_lock;

static void saturating_add(uint64_t* value, uint64_t amount) {
    *value = UINT64_MAX - *value < amount ? UINT64_MAX : *value + amount;
}

static void checked_release(uint64_t* value, uint64_t amount) {
    if (*value >= amount) *value -= amount;
}

void audit_metric_add(AuditMetric metric, uint64_t amount) {
    if ((uint32_t)metric >= AUDIT_METRIC_COUNT || amount == 0) return;
    uint64_t irq_state = spinlock_acquire_irqsave(&g_metrics_lock);
    saturating_add(&g_metrics[metric], amount);
    spinlock_release(&g_metrics_lock);
    spinlock_irq_restore(irq_state);
}

void audit_metric_resident_add(uint64_t pages) {
    uint64_t irq_state = spinlock_acquire_irqsave(&g_metrics_lock);
    saturating_add(&g_resident_pages, pages);
    spinlock_release(&g_metrics_lock);
    spinlock_irq_restore(irq_state);
}

void audit_metric_resident_release(uint64_t pages) {
    uint64_t irq_state = spinlock_acquire_irqsave(&g_metrics_lock);
    checked_release(&g_resident_pages, pages);
    spinlock_release(&g_metrics_lock);
    spinlock_irq_restore(irq_state);
}

void audit_metric_commit_add(uint64_t pages) {
    uint64_t irq_state = spinlock_acquire_irqsave(&g_metrics_lock);
    saturating_add(&g_committed_private_pages, pages);
    spinlock_release(&g_metrics_lock);
    spinlock_irq_restore(irq_state);
}

void audit_metric_commit_release(uint64_t pages) {
    uint64_t irq_state = spinlock_acquire_irqsave(&g_metrics_lock);
    checked_release(&g_committed_private_pages, pages);
    spinlock_release(&g_metrics_lock);
    spinlock_irq_restore(irq_state);
}

void audit_metrics_snapshot(NevaItemCDiagnosticsV1* output) {
    if (!output) return;
    uint64_t irq_state = spinlock_acquire_irqsave(&g_metrics_lock);
    *output = (NevaItemCDiagnosticsV1){
        .magic = NEVA_ITEM_C_DIAGNOSTICS_MAGIC,
        .version = NEVA_ITEM_C_DIAGNOSTICS_VERSION,
        .size = sizeof(*output),
        .minor_faults = g_metrics[AUDIT_METRIC_MINOR_FAULT],
        .cow_faults = g_metrics[AUDIT_METRIC_COW_FAULT],
        .pager_faults = g_metrics[AUDIT_METRIC_PAGER_FAULT],
        .resident_pages = g_resident_pages,
        .committed_private_pages = g_committed_private_pages,
        .quota_rejects = g_metrics[AUDIT_METRIC_QUOTA_REJECT],
        .pager_cache_hits = g_metrics[AUDIT_METRIC_PAGER_CACHE_HIT],
        .pager_cache_misses = g_metrics[AUDIT_METRIC_PAGER_CACHE_MISS],
        .pager_cache_evictions = g_metrics[AUDIT_METRIC_PAGER_CACHE_EVICTION],
        .pager_writebacks_started =
            g_metrics[AUDIT_METRIC_PAGER_WRITEBACK_STARTED],
        .pager_writebacks_completed =
            g_metrics[AUDIT_METRIC_PAGER_WRITEBACK_COMPLETED],
        .pager_writebacks_failed =
            g_metrics[AUDIT_METRIC_PAGER_WRITEBACK_FAILED],
        .event_wake_signaled = g_metrics[AUDIT_METRIC_EVENT_WAKE_SIGNALED],
        .event_wake_completed = g_metrics[AUDIT_METRIC_EVENT_WAKE_COMPLETED],
        .event_wake_timed_out = g_metrics[AUDIT_METRIC_EVENT_WAKE_TIMED_OUT],
        .event_wake_interrupted = g_metrics[AUDIT_METRIC_EVENT_WAKE_INTERRUPTED],
        .event_wake_revoked = g_metrics[AUDIT_METRIC_EVENT_WAKE_REVOKED],
    };
    spinlock_release(&g_metrics_lock);
    spinlock_irq_restore(irq_state);
}
