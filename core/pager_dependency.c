#include "pager_dependency.h"

#include <stddef.h>

#include "spinlock.h"
#include "thread.h"

extern void* kmalloc(size_t size);
extern void kfree(void* ptr);

typedef struct {
    NevaThread* owner;
    uint64_t source_pager_id;
    uint64_t target_pager_id;
} PagerDependencyEdge;

typedef struct {
    uint32_t active_count;
    PagerDependencyEdge edges[NEVA_MAX_THREADS];
    uint64_t pending[NEVA_MAX_THREADS + 1U];
    uint64_t visited[NEVA_MAX_THREADS + 1U];
} PagerDependencyTable;

static struct {
    _Alignas(64) SpinLock lock;
    PagerDependencyTable* table;
} g_dependency_state = { 0 };

static int pager_dependency_path_reaches(PagerDependencyTable* table,
                                         uint64_t start_pager_id,
                                         uint64_t target_pager_id) {
    uint64_t* pending = table->pending;
    uint64_t* visited = table->visited;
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

        for (uint32_t index = 0; index < table->active_count; index++) {
            PagerDependencyEdge* edge = &table->edges[index];
            if (edge->source_pager_id != pager_id) continue;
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
    if (__atomic_load_n(&g_dependency_state.table, __ATOMIC_ACQUIRE) == NULL) {
        PagerDependencyTable* allocated = (PagerDependencyTable*)kmalloc(
            sizeof(PagerDependencyTable));
        if (!allocated) return NEVA_STATUS_NO_MEMORY;
        uint64_t init_irq = spinlock_acquire_irqsave(&g_dependency_state.lock);
        if (g_dependency_state.table == NULL) {
            __atomic_store_n(&g_dependency_state.table, allocated, __ATOMIC_RELEASE);
            allocated = NULL;
        }
        spinlock_release(&g_dependency_state.lock);
        spinlock_irq_restore(init_irq);
        if (allocated) kfree(allocated);
    }

    uint64_t irq_state = spinlock_acquire_irqsave(&g_dependency_state.lock);
    PagerDependencyTable* table = g_dependency_state.table;
    NevaStatus status = NEVA_STATUS_OK;
    for (uint32_t index = 0; index < table->active_count; index++) {
        if (table->edges[index].owner == owner) {
            status = NEVA_STATUS_ALREADY_EXISTS;
            break;
        }
    }
    if (status == NEVA_STATUS_OK
        && pager_dependency_path_reaches(
               table, target_pager_id, source_pager_id)) {
        status = NEVA_STATUS_BAD_STATE;
    } else if (status == NEVA_STATUS_OK
               && table->active_count >= NEVA_MAX_THREADS) {
        status = NEVA_STATUS_LIMIT_REACHED;
    }
    if (status == NEVA_STATUS_OK) {
        table->edges[table->active_count++] = (PagerDependencyEdge){
            .owner = owner,
            .source_pager_id = source_pager_id,
            .target_pager_id = target_pager_id,
        };
    }
    spinlock_release(&g_dependency_state.lock);
    spinlock_irq_restore(irq_state);
    return status;
}

void pager_dependency_release(NevaThread* owner) {
    if (!owner) return;
    if (__atomic_load_n(&g_dependency_state.table, __ATOMIC_ACQUIRE) == NULL) return;
    uint64_t irq_state = spinlock_acquire_irqsave(&g_dependency_state.lock);
    PagerDependencyTable* table = g_dependency_state.table;
    if (table) {
        for (uint32_t index = 0; index < table->active_count; index++) {
            if (table->edges[index].owner == owner) {
                uint32_t last = --table->active_count;
                if (index != last) {
                    table->edges[index] = table->edges[last];
                }
                table->edges[last] = (PagerDependencyEdge){ 0 };
                break;
            }
        }
    }
    spinlock_release(&g_dependency_state.lock);
    spinlock_irq_restore(irq_state);
}
