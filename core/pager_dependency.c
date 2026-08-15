#include "pager_dependency.h"

#include <stddef.h>

#include "spinlock.h"
#include "thread.h"

typedef struct {
    NevaThread* owner;
    uint64_t source_pager_id;
    uint64_t target_pager_id;
} PagerDependencyEdge;

static SpinLock g_dependency_lock = { 0 };
static PagerDependencyEdge g_dependency_edges[NEVA_MAX_THREADS];

static int pager_dependency_path_reaches(uint64_t start_pager_id,
                                         uint64_t target_pager_id) {
    uint64_t pending[NEVA_MAX_THREADS + 1U] = { 0 };
    uint64_t visited[NEVA_MAX_THREADS + 1U] = { 0 };
    uint32_t pending_count = 1;
    uint32_t visited_count = 0;
    pending[0] = start_pager_id;

    while (pending_count > 0) {
        uint64_t pager_id = pending[--pending_count];
        if (pager_id == target_pager_id) return 1;
        int already_visited = 0;
        for (uint32_t index = 0; index < visited_count; index++) {
            if (visited[index] == pager_id) {
                already_visited = 1;
                break;
            }
        }
        if (already_visited) continue;
        if (visited_count >= NEVA_MAX_THREADS + 1U) return 1;
        visited[visited_count++] = pager_id;

        for (uint32_t index = 0; index < NEVA_MAX_THREADS; index++) {
            PagerDependencyEdge* edge = &g_dependency_edges[index];
            if (!edge->owner || edge->source_pager_id != pager_id) continue;
            int queued = 0;
            for (uint32_t queued_index = 0;
                 queued_index < pending_count; queued_index++) {
                if (pending[queued_index] == edge->target_pager_id) {
                    queued = 1;
                    break;
                }
            }
            if (!queued) {
                if (pending_count >= NEVA_MAX_THREADS + 1U) return 1;
                pending[pending_count++] = edge->target_pager_id;
            }
        }
    }
    return 0;
}

NevaStatus pager_dependency_admit(NevaThread* owner,
                                  uint64_t source_pager_id,
                                  uint64_t target_pager_id) {
    if (!owner || source_pager_id == 0 || target_pager_id == 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint64_t irq_state = spinlock_acquire_irqsave(&g_dependency_lock);
    NevaStatus status = NEVA_STATUS_OK;
    PagerDependencyEdge* available = NULL;
    for (uint32_t index = 0; index < NEVA_MAX_THREADS; index++) {
        PagerDependencyEdge* edge = &g_dependency_edges[index];
        if (edge->owner == owner) {
            status = NEVA_STATUS_ALREADY_EXISTS;
            break;
        }
        if (!edge->owner && !available) available = edge;
    }
    if (status == NEVA_STATUS_OK
        && pager_dependency_path_reaches(
               target_pager_id, source_pager_id)) {
        status = NEVA_STATUS_BAD_STATE;
    } else if (status == NEVA_STATUS_OK && !available) {
        status = NEVA_STATUS_LIMIT_REACHED;
    }
    if (status == NEVA_STATUS_OK) {
        *available = (PagerDependencyEdge){
            .owner = owner,
            .source_pager_id = source_pager_id,
            .target_pager_id = target_pager_id,
        };
    }
    spinlock_release(&g_dependency_lock);
    spinlock_irq_restore(irq_state);
    return status;
}

void pager_dependency_release(NevaThread* owner) {
    if (!owner) return;
    uint64_t irq_state = spinlock_acquire_irqsave(&g_dependency_lock);
    for (uint32_t index = 0; index < NEVA_MAX_THREADS; index++) {
        if (g_dependency_edges[index].owner == owner) {
            g_dependency_edges[index] = (PagerDependencyEdge){ 0 };
            break;
        }
    }
    spinlock_release(&g_dependency_lock);
    spinlock_irq_restore(irq_state);
}
