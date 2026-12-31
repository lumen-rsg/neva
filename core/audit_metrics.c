#include "audit_metrics.h"
#include "cpulocal.h"

#include <stddef.h>

#if defined(__SIZEOF_POINTER__) && __SIZEOF_POINTER__ == 8
#define AUDIT_METRICS_LOCKFREE 1
#else
#define AUDIT_METRICS_LOCKFREE 0
#include "spinlock.h"
static _Alignas(64) SpinLock g_metrics_lock;
#endif

typedef struct {
    _Alignas(64) uint64_t counters[AUDIT_METRIC_COUNT];
} AuditCpuMetrics;

static AuditCpuMetrics g_cpu_metrics[MAX_CPUS];
static _Alignas(64) uint64_t g_resident_pages;
static _Alignas(64) uint64_t g_committed_private_pages;

static inline uint32_t audit_cpu_index(void) {
#if defined(NEVA_HOST_TEST) || (defined(__STDC_HOSTED__) && __STDC_HOSTED__ != 0)
    return 0U;
#else
    CpuLocal* cpu = cpulocal_get();
    uint32_t id = cpu ? cpu->cpu_id : 0U;
    return id < MAX_CPUS ? id : 0U;
#endif
}

static uint64_t saturating_u64_add(uint64_t a, uint64_t b) {
    return (UINT64_MAX - a < b) ? UINT64_MAX : (a + b);
}

static void saturating_add(uint64_t* value, uint64_t amount) {
#if AUDIT_METRICS_LOCKFREE
    uint64_t cur = __atomic_load_n(value, __ATOMIC_RELAXED);
    if (__builtin_expect(UINT64_MAX - cur >= amount, 1)) {
        (void)__atomic_fetch_add(value, amount, __ATOMIC_RELAXED);
        return;
    }
    for (;;) {
        uint64_t next = UINT64_MAX - cur < amount ? UINT64_MAX : cur + amount;
        if (__atomic_compare_exchange_n(value, &cur, next, 1,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            return;
        }
    }
#else
    uint64_t irq_state = spinlock_acquire_irqsave(&g_metrics_lock);
    *value = UINT64_MAX - *value < amount ? UINT64_MAX : *value + amount;
    spinlock_release(&g_metrics_lock);
    spinlock_irq_restore(irq_state);
#endif
}

static void checked_release(uint64_t* value, uint64_t amount) {
#if AUDIT_METRICS_LOCKFREE
    uint64_t cur = __atomic_load_n(value, __ATOMIC_RELAXED);
    for (;;) {
        if (cur < amount) return;
        uint64_t next = cur - amount;
        if (__atomic_compare_exchange_n(value, &cur, next, 1,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            return;
        }
    }
#else
    uint64_t irq_state = spinlock_acquire_irqsave(&g_metrics_lock);
    if (*value >= amount) *value -= amount;
    spinlock_release(&g_metrics_lock);
    spinlock_irq_restore(irq_state);
#endif
}

static inline uint64_t metric_read(const uint64_t* value) {
#if AUDIT_METRICS_LOCKFREE
    return __atomic_load_n(value, __ATOMIC_RELAXED);
#else
    return *value;
#endif
}

static uint64_t metric_sum(AuditMetric metric) {
    uint64_t total = 0;
    for (uint32_t cpu = 0; cpu < MAX_CPUS; cpu++) {
        total = saturating_u64_add(
            total, metric_read(&g_cpu_metrics[cpu].counters[metric]));
    }
    return total;
}

void audit_metric_add(AuditMetric metric, uint64_t amount) {
    if ((uint32_t)metric >= AUDIT_METRIC_COUNT || amount == 0) return;
    uint32_t cpu = audit_cpu_index();
#if AUDIT_METRICS_LOCKFREE
    (void)__atomic_fetch_add(&g_cpu_metrics[cpu].counters[metric],
                             amount, __ATOMIC_RELAXED);
#else
    saturating_add(&g_cpu_metrics[cpu].counters[metric], amount);
#endif
}

void audit_metric_resident_add(uint64_t pages) {
    if (pages == 0) return;
    saturating_add(&g_resident_pages, pages);
}

void audit_metric_resident_release(uint64_t pages) {
    if (pages == 0) return;
    checked_release(&g_resident_pages, pages);
}

void audit_metric_commit_add(uint64_t pages) {
    if (pages == 0) return;
    saturating_add(&g_committed_private_pages, pages);
}

void audit_metric_commit_release(uint64_t pages) {
    if (pages == 0) return;
    checked_release(&g_committed_private_pages, pages);
}

void audit_metrics_snapshot(NevaItemCDiagnosticsV1* output) {
    if (!output) return;
#if !AUDIT_METRICS_LOCKFREE
    uint64_t irq_state = spinlock_acquire_irqsave(&g_metrics_lock);
#endif
    *output = (NevaItemCDiagnosticsV1){
        .magic = NEVA_ITEM_C_DIAGNOSTICS_MAGIC,
        .version = NEVA_ITEM_C_DIAGNOSTICS_VERSION,
        .size = sizeof(*output),
        .minor_faults = metric_sum(AUDIT_METRIC_MINOR_FAULT),
        .cow_faults = metric_sum(AUDIT_METRIC_COW_FAULT),
        .pager_faults = metric_sum(AUDIT_METRIC_PAGER_FAULT),
        .resident_pages = metric_read(&g_resident_pages),
        .committed_private_pages = metric_read(&g_committed_private_pages),
        .quota_rejects = metric_sum(AUDIT_METRIC_QUOTA_REJECT),
        .pager_cache_hits = metric_sum(AUDIT_METRIC_PAGER_CACHE_HIT),
        .pager_cache_misses = metric_sum(AUDIT_METRIC_PAGER_CACHE_MISS),
        .pager_cache_evictions = metric_sum(AUDIT_METRIC_PAGER_CACHE_EVICTION),
        .pager_writebacks_started =
            metric_sum(AUDIT_METRIC_PAGER_WRITEBACK_STARTED),
        .pager_writebacks_completed =
            metric_sum(AUDIT_METRIC_PAGER_WRITEBACK_COMPLETED),
        .pager_writebacks_failed =
            metric_sum(AUDIT_METRIC_PAGER_WRITEBACK_FAILED),
        .event_wake_signaled = metric_sum(AUDIT_METRIC_EVENT_WAKE_SIGNALED),
        .event_wake_completed = metric_sum(AUDIT_METRIC_EVENT_WAKE_COMPLETED),
        .event_wake_timed_out = metric_sum(AUDIT_METRIC_EVENT_WAKE_TIMED_OUT),
        .event_wake_interrupted =
            metric_sum(AUDIT_METRIC_EVENT_WAKE_INTERRUPTED),
        .event_wake_revoked = metric_sum(AUDIT_METRIC_EVENT_WAKE_REVOKED),
    };
#if !AUDIT_METRICS_LOCKFREE
    spinlock_release(&g_metrics_lock);
    spinlock_irq_restore(irq_state);
#endif
}
