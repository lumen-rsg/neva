#include "sched_internal.h"
#include "arch_cpu.h"
#include "cpulocal.h"
#include "debug.h"
#include "irq_controller.h"
#include "system.h"
#include "timekeeping.h"

#define SCHED_HIGH_STREAK_LIMIT   4U
#define SCHED_AGING_THRESHOLD_NS  20000000ULL
#define SCHED_STEAL_COOLDOWN_NS   2000000ULL
#define SCHED_PID_HASH_BITS       8U
#define SCHED_PID_HASH_BUCKETS    (1U << SCHED_PID_HASH_BITS)

// Cacheline-isolated scheduler globals (eliminating NV-H02 false sharing).
SchedAlignedLock g_sched_lock_line;
SchedAlignedLock g_event_lock_line;

typedef struct {
    _Alignas(64) volatile int active;
} SchedActiveLine;

typedef struct {
    _Alignas(64) uint32_t mask;
} SchedIdleMaskLine;

typedef struct {
    _Alignas(64) uint64_t total_forks;
    uint32_t next_pid;
    uint32_t live_threads;
} SchedCountersLine;

_Static_assert(sizeof(SchedActiveLine) == 64U, "SchedActiveLine must occupy a cacheline");
_Static_assert(sizeof(SchedIdleMaskLine) == 64U, "SchedIdleMaskLine must occupy a cacheline");
_Static_assert(sizeof(SchedCountersLine) == 64U, "SchedCountersLine must occupy a cacheline");

// Exported symbol name preserved for core/trap/entry.c and core/trap/irq.c.
_Alignas(64) volatile int g_scheduler_active = 0;
static _Alignas(64) uint8_t g_scheduler_active_pad[60];

static SchedIdleMaskLine g_sched_idle_mask;
static SchedCountersLine g_sched_counters = {
    .total_forks = 0,
    .next_pid = 10,
    .live_threads = 0,
};

CpuSchedStats g_cpu_sched_stats[MAX_CPUS];
static CpuRunqueue g_cpu_runqueues[MAX_CPUS];

NevaThread* g_sched_threads[SCHED_MAX_THREADS];
static NevaThread* g_pid_hash[SCHED_PID_HASH_BUCKETS];
static uint16_t g_free_slots[SCHED_MAX_THREADS];
static uint32_t g_free_slot_top = 0;
int g_sched_thread_count = 0;
uint64_t g_sched_next_wait_sequence = 1;
static uint32_t reserved_thread_slots = 0;

uint32_t sched_cpu_count_clamped(void) {
    uint32_t count = g_cpu_count;
    if (count == 0U) return 1U;
    return (count > MAX_CPUS) ? MAX_CPUS : count;
}

static inline uint32_t pid_hash_bucket(uint32_t pid) {
    return (pid * 2654435761U) >> (32U - SCHED_PID_HASH_BITS);
}

static void pid_hash_insert_locked(NevaThread* thread) {
    uint32_t bucket = pid_hash_bucket(thread->id);
    thread->pid_hash_next = g_pid_hash[bucket];
    g_pid_hash[bucket] = thread;
}

static void pid_hash_remove_locked(NevaThread* thread) {
    uint32_t bucket = pid_hash_bucket(thread->id);
    NevaThread** pp = &g_pid_hash[bucket];
    while (*pp) {
        if (*pp == thread) {
            *pp = thread->pid_hash_next;
            thread->pid_hash_next = NULL;
            return;
        }
        pp = &(*pp)->pid_hash_next;
    }
}

NevaThread* sched_lookup_pid_locked(uint32_t pid) {
    if (pid == 0U) return NULL;
    uint32_t bucket = pid_hash_bucket(pid);
    for (NevaThread* t = g_pid_hash[bucket]; t; t = t->pid_hash_next) {
        if (t->id == pid) return t;
    }
    return NULL;
}

void sched_registry_remove_slot_locked(NevaThread* thread) {
    if (!thread) return;
    pid_hash_remove_locked(thread);
    int slot = -1;
    int32_t hint = thread->sched_index;
    if (hint >= 0 && hint < g_sched_thread_count
        && g_sched_threads[hint] == thread) {
        slot = hint;
    } else {
        for (int i = 0; i < g_sched_thread_count; i++) {
            if (g_sched_threads[i] == thread) {
                slot = i;
                break;
            }
        }
    }
    if (slot >= 0) {
        g_sched_threads[slot] = NULL;
        thread->sched_index = -1;
        __atomic_fetch_sub(&g_sched_counters.live_threads, 1U, __ATOMIC_RELAXED);
        if (slot == g_sched_thread_count - 1) {
            g_sched_thread_count--;
        } else if (g_free_slot_top < SCHED_MAX_THREADS) {
            g_free_slots[g_free_slot_top++] = (uint16_t)slot;
        }
    }
}

uint32_t sched_live_thread_count(void) {
    return __atomic_load_n(&g_sched_counters.live_threads, __ATOMIC_ACQUIRE);
}

void sched_thread_pin_ref(NevaThread* thread) {
    if (!thread) return;
    __atomic_fetch_add(&thread->lifecycle_refs, 1U, __ATOMIC_ACQ_REL);
}

void sched_thread_unpin_ref(NevaThread* thread) {
    if (!thread) return;
    uint32_t prev = __atomic_fetch_sub(&thread->lifecycle_refs, 1U, __ATOMIC_ACQ_REL);
    if (prev == 1U && __atomic_load_n(&thread->state, __ATOMIC_ACQUIRE) >= THREAD_ZOMBIE) {
        sched_wake_kreaper();
    }
}

// ============================================================================
// Lock-free Idle CPU Mask & Affinity-Aware Placement (NV-C01 / NV-H14)
// ============================================================================

void sched_cpu_mark_busy(uint32_t cpu_id) {
    if (cpu_id < 32U) {
        __atomic_fetch_and(&g_sched_idle_mask.mask, ~(1U << cpu_id), __ATOMIC_ACQ_REL);
    }
}

void sched_cpu_mark_idle(uint32_t cpu_id) {
    if (cpu_id < 32U) {
        // Sequential-consistency barrier pairs with runqueue count check in
        // scheduler_idle() to prevent lost wakeups without a global lock.
        __atomic_fetch_or(&g_sched_idle_mask.mask, (1U << cpu_id), __ATOMIC_SEQ_CST);
    }
}

static uint32_t sched_allowed_cpu_mask(const NevaThread* thread) {
    uint32_t cpus = sched_cpu_count_clamped();
    uint32_t valid = (cpus >= 32U) ? UINT32_MAX : ((1U << cpus) - 1U);
    uint32_t allowed = (thread && thread->cpu_affinity_mask != 0U)
        ? (thread->cpu_affinity_mask & valid) : valid;
    return allowed != 0U ? allowed : 1U;
}

static int sched_claim_idle_bit(uint32_t bit) {
    uint32_t cur = __atomic_load_n(&g_sched_idle_mask.mask, __ATOMIC_ACQUIRE);
    while ((cur & bit) != 0U) {
        if (__atomic_compare_exchange_n(&g_sched_idle_mask.mask, &cur, cur & ~bit,
                                        0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            return 1;
        }
    }
    return 0;
}

static uint32_t sched_select_target_cpu(const NevaThread* thread) {
    uint32_t cpus = sched_cpu_count_clamped();
    if (cpus <= 1U) return 0U;

    uint32_t allowed = sched_allowed_cpu_mask(thread);
    uint32_t idle_mask = __atomic_load_n(&g_sched_idle_mask.mask, __ATOMIC_ACQUIRE);

    // 1. Prefer last_cpu when it is allowed and idle (warm L1/L2 + zero delay).
    uint32_t last = thread ? thread->last_cpu : THREAD_CPU_NONE;
    if (last < cpus && (allowed & (1U << last)) != 0U
        && (idle_mask & (1U << last)) != 0U) {
        return last;
    }

    // 2. Otherwise pick any other idle allowed CPU rather than stacking onto a
    // busy CPU while cores sit idle.
    uint32_t idle_allowed = allowed & idle_mask;
    if (idle_allowed != 0U) {
        return (uint32_t)__builtin_ctz(idle_allowed);
    }

    // 3. All allowed CPUs are busy: compute effective load (queued + running).
    uint32_t best_cpu = (uint32_t)__builtin_ctz(allowed);
    uint32_t min_load = UINT32_MAX;
    uint32_t last_load = UINT32_MAX;
    for (uint32_t c = 0; c < cpus; c++) {
        if ((allowed & (1U << c)) == 0U) continue;
        uint32_t load = __atomic_load_n(&g_cpu_runqueues[c].count, __ATOMIC_RELAXED) + 1U;
        if (c == last) last_load = load;
        if (load < min_load) {
            min_load = load;
            best_cpu = c;
        }
    }

    // Keep thread cache-sticky on last_cpu if it is within 1 thread of min_load.
    if (last < cpus && (allowed & (1U << last)) != 0U && last_load <= min_load + 1U) {
        return last;
    }
    return best_cpu;
}

uint32_t sched_local_runq_count(uint32_t cpu_id) {
    if (cpu_id >= MAX_CPUS) cpu_id = 0U;
    return __atomic_load_n(&g_cpu_runqueues[cpu_id].count, __ATOMIC_ACQUIRE);
}

int sched_any_runq_nonempty(void) {
    uint32_t cpus = sched_cpu_count_clamped();
    for (uint32_t c = 0; c < cpus; c++) {
        if (__atomic_load_n(&g_cpu_runqueues[c].count, __ATOMIC_ACQUIRE) != 0U) {
            return 1;
        }
    }
    return 0;
}

// ============================================================================
// Per-CPU Runqueue Operations (Level 4: rq->lock; caller holds thread->state_lock)
// ============================================================================

void sched_runq_enqueue_state_locked(NevaThread* thread, uint64_t now_ns) {
    if (!thread || thread->state != THREAD_READY) return;
    if (__atomic_load_n(&thread->rq_queued, __ATOMIC_ACQUIRE) != 0U) return;
    if (__atomic_load_n(&thread->on_cpu, __ATOMIC_ACQUIRE) != 0U) return;

    uint32_t prio = (uint32_t)thread->priority;
    if (prio >= THREAD_PRIORITY_COUNT) prio = THREAD_PRIORITY_LOW;
    uint32_t target_cpu = sched_select_target_cpu(thread);
    CpuRunqueue* rq = &g_cpu_runqueues[target_cpu];

    spinlock_acquire(&rq->lock);
    thread->rq_prev = rq->tail[prio];
    thread->rq_next = NULL;
    if (rq->tail[prio]) rq->tail[prio]->rq_next = thread;
    else rq->head[prio] = thread;
    rq->tail[prio] = thread;
    rq->prio_mask |= (1U << prio);
    __atomic_store_n(&rq->count, rq->count + 1U, __ATOMIC_RELEASE);

    thread->rq_cpu = target_cpu;
    thread->rq_prio = (uint8_t)prio;
    thread->rq_enqueued_ns = (prio == THREAD_PRIORITY_LOW) ? now_ns : 0ULL;
    __atomic_store_n(&thread->rq_queued, 1U, __ATOMIC_RELEASE);
    spinlock_release(&rq->lock);
}

void sched_runq_remove_state_locked(NevaThread* thread) {
    if (!thread || __atomic_load_n(&thread->rq_queued, __ATOMIC_ACQUIRE) == 0U) return;
    uint32_t cpu = thread->rq_cpu;
    if (cpu >= MAX_CPUS) {
        __atomic_store_n(&thread->rq_queued, 0U, __ATOMIC_RELEASE);
        thread->rq_cpu = THREAD_CPU_NONE;
        return;
    }

    CpuRunqueue* rq = &g_cpu_runqueues[cpu];
    spinlock_acquire(&rq->lock);
    if (__atomic_load_n(&thread->rq_queued, __ATOMIC_ACQUIRE) != 0U
        && thread->rq_cpu == cpu) {
        uint32_t prio = thread->rq_prio;
        if (prio < THREAD_PRIORITY_COUNT) {
            NevaThread* prev = thread->rq_prev;
            NevaThread* next = thread->rq_next;
            if (prev) prev->rq_next = next;
            else if (rq->head[prio] == thread) rq->head[prio] = next;
            if (next) next->rq_prev = prev;
            else if (rq->tail[prio] == thread) rq->tail[prio] = prev;
            if (!rq->head[prio]) rq->prio_mask &= ~(1U << prio);
            if (rq->count > 0U) {
                __atomic_store_n(&rq->count, rq->count - 1U, __ATOMIC_RELEASE);
            }
        }
        thread->rq_prev = NULL;
        thread->rq_next = NULL;
        thread->rq_cpu = THREAD_CPU_NONE;
        __atomic_store_n(&thread->rq_queued, 0U, __ATOMIC_RELEASE);
    }
    spinlock_release(&rq->lock);
}

static void rq_unlink_node_locked(CpuRunqueue* rq, NevaThread* t, uint32_t prio) {
    NevaThread* prev = t->rq_prev;
    NevaThread* next = t->rq_next;
    if (prev) prev->rq_next = next;
    else if (rq->head[prio] == t) rq->head[prio] = next;
    if (next) next->rq_prev = prev;
    else if (rq->tail[prio] == t) rq->tail[prio] = prev;
    if (!rq->head[prio]) rq->prio_mask &= ~(1U << prio);
    if (rq->count > 0U) {
        __atomic_store_n(&rq->count, rq->count - 1U, __ATOMIC_RELEASE);
    }
    t->rq_prev = NULL;
    t->rq_next = NULL;
    t->rq_cpu = THREAD_CPU_NONE;
    // Pin lifecycle_refs BEFORE clearing rq_queued so concurrent reaper/kill
    // sees lifecycle_refs >= 1 once rq_queued drops to 0.
    __atomic_fetch_add(&t->lifecycle_refs, 1U, __ATOMIC_ACQ_REL);
    __atomic_store_n(&t->rq_queued, 0U, __ATOMIC_RELEASE);
}

static NevaThread* sched_pop_local_pinned(uint32_t cpu_id, uint64_t now_ns) {
    CpuRunqueue* rq = &g_cpu_runqueues[cpu_id];
    if (__atomic_load_n(&rq->count, __ATOMIC_ACQUIRE) == 0U) return NULL;

    spinlock_acquire(&rq->lock);
    if (rq->prio_mask == 0U) {
        spinlock_release(&rq->lock);
        return NULL;
    }

    uint32_t prio = (uint32_t)__builtin_ctz(rq->prio_mask);
    if (prio == THREAD_PRIORITY_HIGH
        && (rq->prio_mask & (1U << THREAD_PRIORITY_LOW)) != 0U) {
        NevaThread* low_head = rq->head[THREAD_PRIORITY_LOW];
        int aged = low_head && low_head->rq_enqueued_ns != 0ULL
            && now_ns >= low_head->rq_enqueued_ns
            && (now_ns - low_head->rq_enqueued_ns) >= SCHED_AGING_THRESHOLD_NS;
        if (rq->high_streak >= SCHED_HIGH_STREAK_LIMIT || aged) {
            prio = THREAD_PRIORITY_LOW;
        }
    }

    NevaThread* picked = rq->head[prio];
    if (picked) {
        rq_unlink_node_locked(rq, picked, prio);
        if (prio == THREAD_PRIORITY_HIGH) rq->high_streak++;
        else rq->high_streak = 0U;
    }
    spinlock_release(&rq->lock);
    return picked;
}

static NevaThread* sched_steal_from_cpu_pinned(uint32_t victim_cpu,
                                               uint32_t thief_cpu,
                                               uint32_t min_victim_count,
                                               int enforce_migration_cooldown,
                                               uint64_t now_ns) {
    CpuRunqueue* rq = &g_cpu_runqueues[victim_cpu];
    if (__atomic_load_n(&rq->count, __ATOMIC_ACQUIRE) < min_victim_count) {
        return NULL;
    }

    spinlock_acquire(&rq->lock);
    if (rq->count < min_victim_count || rq->prio_mask == 0U) {
        spinlock_release(&rq->lock);
        return NULL;
    }

    uint32_t thief_bit = (thief_cpu < 32U) ? (1U << thief_cpu) : 0U;
    uint32_t mask = rq->prio_mask;
    NevaThread* stolen = NULL;
    while (mask != 0U && !stolen) {
        uint32_t prio = (uint32_t)__builtin_ctz(mask);
        mask &= ~(1U << prio);
        for (NevaThread* t = rq->head[prio]; t; t = t->rq_next) {
            if (t->cpu_affinity_mask != 0U
                && (t->cpu_affinity_mask & thief_bit) == 0U) {
                continue;
            }
            if (enforce_migration_cooldown && t->last_migrated_ns != 0ULL
                && now_ns >= t->last_migrated_ns
                && (now_ns - t->last_migrated_ns) < SCHED_STEAL_COOLDOWN_NS) {
                continue;
            }
            rq_unlink_node_locked(rq, t, prio);
            stolen = t;
            break;
        }
    }
    spinlock_release(&rq->lock);
    return stolen;
}

static NevaThread* sched_try_activate_candidate(NevaThread* cand, uint32_t cpu_id,
                                                int migrated, uint64_t now_ns,
                                                CpuLocal* cl) {
    spinlock_acquire(&cand->state_lock);
    if (cand->state == THREAD_READY
        && __atomic_load_n(&cand->on_cpu, __ATOMIC_ACQUIRE) == 0U
        && __atomic_load_n(&cand->rq_queued, __ATOMIC_ACQUIRE) == 0U) {
        __atomic_store_n(&cl->current_thread, cand, __ATOMIC_RELEASE);
        cand->state = THREAD_RUNNING;
        __atomic_store_n(&cand->running_cpu, cpu_id, __ATOMIC_RELEASE);
        cand->last_cpu = cpu_id;
        if (migrated) cand->last_migrated_ns = now_ns;
        __atomic_store_n(&cand->on_cpu, 1U, __ATOMIC_RELEASE);
        spinlock_release(&cand->state_lock);
        // Safe to drop temporary pin now that on_cpu == 1 protects cand.
        sched_thread_unpin_ref(cand);
        return cand;
    }
    spinlock_release(&cand->state_lock);
    sched_thread_unpin_ref(cand);
    return NULL;
}

// Dequeue and activate the next runnable thread on cpu_id using ONLY per-CPU
// rq->lock (Level 4) and per-thread state_lock (Level 3) — zero g_sched_lock!
// Caller must have IRQs masked.
NevaThread* sched_dequeue_and_activate(uint32_t cpu_id, int has_local_runnable,
                                       uint64_t now_ns, CpuLocal* cl) {
    if (cpu_id >= MAX_CPUS) cpu_id = 0U;

    // Fast path: local per-CPU runqueue.
    for (;;) {
        NevaThread* local = sched_pop_local_pinned(cpu_id, now_ns);
        if (!local) break;
        NevaThread* active = sched_try_activate_candidate(local, cpu_id, 0,
                                                          now_ns, cl);
        if (active) return active;
    }

    // Work-stealing load balancing across peers.
    uint32_t cpus = sched_cpu_count_clamped();
    if (cpus <= 1U) return NULL;

    // Enforce >= 2ms steal cooldown when this CPU already has a runnable thread
    // (has_local_runnable != 0) and require victim count >= 2 to prevent (1,2)
    // <-> (2,1) cross-CPU ping-pong every 4ms quantum.
    uint32_t min_victim = has_local_runnable ? 2U : 1U;
    if (has_local_runnable) {
        uint64_t last_steal = g_cpu_runqueues[cpu_id].last_steal_ns;
        if (last_steal != 0ULL && now_ns >= last_steal
            && (now_ns - last_steal) < SCHED_STEAL_COOLDOWN_NS) {
            return NULL;
        }
    }

    uint32_t best_victim = THREAD_CPU_NONE;
    uint32_t best_count = min_victim - 1U;
    for (uint32_t offset = 1U; offset < cpus; offset++) {
        uint32_t c = (cpu_id + offset) % cpus;
        uint32_t cnt = __atomic_load_n(&g_cpu_runqueues[c].count, __ATOMIC_RELAXED);
        if (cnt > best_count) {
            best_count = cnt;
            best_victim = c;
        }
    }

    if (best_victim != THREAD_CPU_NONE) {
        NevaThread* stolen = sched_steal_from_cpu_pinned(
            best_victim, cpu_id, min_victim, 1, now_ns);
        if (stolen) {
            NevaThread* active = sched_try_activate_candidate(stolen, cpu_id, 1,
                                                              now_ns, cl);
            if (active) {
                g_cpu_runqueues[cpu_id].last_steal_ns = now_ns;
                return active;
            }
        }
    }

    for (uint32_t offset = 1U; offset < cpus; offset++) {
        uint32_t c = (cpu_id + offset) % cpus;
        if (c == best_victim) continue;
        if (__atomic_load_n(&g_cpu_runqueues[c].count, __ATOMIC_RELAXED) < min_victim) {
            continue;
        }
        NevaThread* stolen = sched_steal_from_cpu_pinned(
            c, cpu_id, min_victim, 1, now_ns);
        if (stolen) {
            NevaThread* active = sched_try_activate_candidate(stolen, cpu_id, 1,
                                                              now_ns, cl);
            if (active) {
                g_cpu_runqueues[cpu_id].last_steal_ns = now_ns;
                return active;
            }
        }
    }

    // If this CPU is going completely idle (no local runnable thread), allow
    // stealing even a recently-migrated thread rather than wasting an idle core.
    if (!has_local_runnable && best_victim != THREAD_CPU_NONE) {
        NevaThread* stolen = sched_steal_from_cpu_pinned(
            best_victim, cpu_id, 1U, 0, now_ns);
        if (stolen) {
            NevaThread* active = sched_try_activate_candidate(stolen, cpu_id, 1,
                                                              now_ns, cl);
            if (active) {
                g_cpu_runqueues[cpu_id].last_steal_ns = now_ns;
                return active;
            }
        }
    }

    return NULL;
}

int sched_pick_idle_cpu(void) {
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    uint32_t mask = __atomic_load_n(&g_sched_idle_mask.mask, __ATOMIC_ACQUIRE);
    if (mask == 0U) return -1;
    CpuLocal* cl = cpulocal_get();
    uint32_t self = cl ? cl->cpu_id : THREAD_CPU_NONE;
    uint32_t candidate = (self < 32U) ? (mask & ~(1U << self)) : mask;
    while (candidate != 0U) {
        uint32_t cpu = (uint32_t)__builtin_ctz(candidate);
        uint32_t bit = 1U << cpu;
        candidate &= ~bit;
        if (sched_claim_idle_bit(bit)) return (int)cpu;
    }
    return -1;
}

int sched_pick_idle_cpu_for_thread(const NevaThread* thread) {
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    uint32_t mask = __atomic_load_n(&g_sched_idle_mask.mask, __ATOMIC_ACQUIRE);
    if (mask == 0U) return -1;
    CpuLocal* cl = cpulocal_get();
    uint32_t self = cl ? cl->cpu_id : THREAD_CPU_NONE;
    uint32_t allowed = sched_allowed_cpu_mask(thread);
    uint32_t self_mask = (self < 32U) ? ~(1U << self) : UINT32_MAX;

    if (thread) {
        uint32_t rq_cpu = thread->rq_cpu;
        if (rq_cpu < 32U && rq_cpu != self) {
            uint32_t bit = 1U << rq_cpu;
            if ((mask & bit) != 0U && (allowed & bit) != 0U
                && sched_claim_idle_bit(bit)) {
                return (int)rq_cpu;
            }
        }
        uint32_t last = thread->last_cpu;
        if (last < 32U && last != self && last != rq_cpu) {
            uint32_t bit = 1U << last;
            if ((mask & bit) != 0U && (allowed & bit) != 0U
                && sched_claim_idle_bit(bit)) {
                return (int)last;
            }
        }
    }

    uint32_t candidate = mask & allowed & self_mask;
    while (candidate != 0U) {
        uint32_t cpu = (uint32_t)__builtin_ctz(candidate);
        uint32_t bit = 1U << cpu;
        candidate &= ~bit;
        if (sched_claim_idle_bit(bit)) return (int)cpu;
    }
    return -1;
}

uint32_t sched_pick_idle_cpus(uint32_t max_cpus) {
    if (max_cpus == 0U) return 0U;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    uint32_t mask = __atomic_load_n(&g_sched_idle_mask.mask, __ATOMIC_ACQUIRE);
    if (mask == 0U) return 0U;
    CpuLocal* cl = cpulocal_get();
    uint32_t self = cl ? cl->cpu_id : THREAD_CPU_NONE;
    uint32_t candidate = (self < 32U) ? (mask & ~(1U << self)) : mask;
    uint32_t selected = 0U;
    while (candidate != 0U && max_cpus > 0U) {
        uint32_t cpu = (uint32_t)__builtin_ctz(candidate);
        uint32_t bit = 1U << cpu;
        candidate &= ~bit;
        if (sched_claim_idle_bit(bit)) {
            selected |= bit;
            max_cpus--;
        }
    }
    return selected;
}

void sched_wake_idle_cpu_if_needed(int target_cpu) {
    if (target_cpu >= 0 && g_scheduler_active) {
        irq_controller_wake_cpu((uint32_t)target_cpu);
    }
}

void sched_wake_idle_cpus_if_needed(uint32_t cpu_mask) {
    if (!g_scheduler_active) return;
    while (cpu_mask != 0U) {
        uint32_t cpu = (uint32_t)__builtin_ctz(cpu_mask);
        cpu_mask &= ~(1U << cpu);
        irq_controller_wake_cpu(cpu);
    }
}

// ============================================================================
// Thread State Transitions & Registry API
// ============================================================================

uint64_t scheduler_signal_state_lock(void) {
    return spinlock_acquire_irqsave(&g_sched_lock);
}

void scheduler_signal_state_unlock(uint64_t flags) {
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
}

void sched_make_runnable_state_locked(NevaThread* thread, uint64_t now_ns) {
    if (!thread) return;
    if (thread->state == THREAD_STOPPED) {
        thread->stop_resume_state = THREAD_READY;
    } else if (thread->state == THREAD_BLOCKED) {
        __atomic_store_n(&thread->state, THREAD_READY, __ATOMIC_RELEASE);
        sched_runq_enqueue_state_locked(thread, now_ns);
    }
}

void sched_mark_blocked_state_locked(NevaThread* thread) {
    if (!thread) return;
    sched_runq_remove_state_locked(thread);
    if (thread->state == THREAD_STOPPED) {
        thread->stop_resume_state = THREAD_BLOCKED;
    } else {
        __atomic_store_n(&thread->state, THREAD_BLOCKED, __ATOMIC_RELEASE);
    }
}

uint32_t scheduler_alloc_pid(void) {
    uint32_t cur = __atomic_load_n(&g_sched_counters.next_pid, __ATOMIC_RELAXED);
    uint32_t pid;
    for (;;) {
        pid = cur;
        uint32_t next = cur + 1U;
        if (next < 10U) next = 10U;
        if (__atomic_compare_exchange_n(&g_sched_counters.next_pid, &cur, next,
                                        0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            break;
        }
    }
    __atomic_fetch_add(&g_sched_counters.total_forks, 1ULL, __ATOMIC_RELAXED);
    (void)g_scheduler_active_pad;
    return pid;
}

int scheduler_thread_count(void) {
    return (int)sched_live_thread_count();
}

static int scheduler_add_thread_locked(NevaThread* thread,
                                       int start_suspended) {
    uint32_t live_count = __atomic_load_n(&g_sched_counters.live_threads, __ATOMIC_RELAXED);
    if (live_count + reserved_thread_slots >= SCHED_MAX_THREADS) return -1;

    int slot = -1;
    while (g_free_slot_top > 0U) {
        uint16_t candidate = g_free_slots[--g_free_slot_top];
        if (candidate < (uint16_t)g_sched_thread_count
            && g_sched_threads[candidate] == NULL) {
            slot = (int)candidate;
            break;
        }
    }
    if (slot == -1 && g_sched_thread_count < SCHED_MAX_THREADS) {
        slot = g_sched_thread_count++;
    }
    if (slot == -1) {
        for (int i = 0; i < g_sched_thread_count; i++) {
            if (g_sched_threads[i] == NULL) {
                slot = i;
                break;
            }
        }
    }
    if (slot < 0) return -1;

    spinlock_init(&thread->state_lock);
    thread->state = start_suspended ? THREAD_BLOCKED : THREAD_READY;
    thread->running_cpu = THREAD_CPU_NONE;
    thread->last_cpu = THREAD_CPU_NONE;
    thread->rq_cpu = THREAD_CPU_NONE;
    thread->rq_prev = NULL;
    thread->rq_next = NULL;
    thread->rq_enqueued_ns = 0;
    thread->last_migrated_ns = 0;
    thread->on_cpu = 0;
    thread->rq_queued = 0;
    thread->rq_prio = 0;
    thread->reap_queued = 0;
    thread->reap_next = NULL;
    thread->pid_hash_next = NULL;
    thread->service_recv_resume_handle = NEVA_INVALID_HANDLE;
    thread->waitset_resume_handle = NEVA_INVALID_HANDLE;
    thread->waitset_resume_out_va = 0;
    thread->waitset_resume_max_items = 0;
    thread->event_any_want_ext = 0;
    thread->ipc_reply_staged = 0;
    thread->ipc_reply_x[0] = 0;
    thread->ipc_reply_x[1] = 0;
    thread->ipc_reply_x[2] = 0;
    thread->lifecycle_refs = 0;
    thread->resources_released = 0;
    thread->reap_requested = 0;
    thread->wait_sequence = 0;
    if (!thread->thread_group_leader) {
        thread->tgid = thread->id;
        thread->tg_live_threads = 1;
        thread->tg_unreaped_siblings = 0;
        thread->tg_exiting = 0;
        thread->tg_leader_exited_early = 0;
        thread->tg_exec_in_progress = 0;
        thread->tg_exec_reviving = 0;
    }
    sched_wait_reset_state_locked(thread);
    thread->sched_index = slot;
    g_sched_threads[slot] = thread;
    pid_hash_insert_locked(thread);
    __atomic_fetch_add(&g_sched_counters.live_threads, 1U, __ATOMIC_RELEASE);

    if (!start_suspended) {
        uint64_t now_ns = (thread->priority == THREAD_PRIORITY_LOW)
            ? timekeeping_monotonic_ns() : 0ULL;
        spinlock_acquire(&thread->state_lock);
        sched_runq_enqueue_state_locked(thread, now_ns);
        spinlock_release(&thread->state_lock);
    }
    return 0;
}

int scheduler_add_thread(NevaThread* thread) {
    return scheduler_add_thread_mode(thread, 0);
}

int scheduler_add_thread_mode(NevaThread* thread, int start_suspended) {
    if (!thread) return -1;
    if (g_scheduler_active
        && sched_live_thread_count() >= (SCHED_MAX_THREADS - 8U)) {
        sched_reap_one_sync(NULL);
    }
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    int result = scheduler_add_thread_locked(thread, start_suspended);
    if (result < 0) LOG_ERROR0("sched: no thread slots!\n");
    int wake_cpu = (result == 0 && !start_suspended)
        ? sched_pick_idle_cpu_for_thread(thread) : -1;
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);

    if (result == 0 && !start_suspended) {
        sched_wake_idle_cpu_if_needed(wake_cpu);
    }
    return result;
}

void scheduler_reap_if_near_limit(void) {
    if (g_scheduler_active
        && sched_live_thread_count() >= (SCHED_MAX_THREADS - 8U)) {
        sched_reap_one_sync(NULL);
    }
}

int scheduler_add_group_thread_no_reap(NevaThread* leader, NevaThread* sibling) {
    if (!leader || !sibling) return -1;
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    int result = -1;
    if (!leader->tg_exiting
        && !leader->tg_exec_in_progress
        && (leader->state < THREAD_DYING || leader->tg_leader_exited_early)
        && leader->tg_live_threads > 0
        && scheduler_add_thread_locked(sibling, 0) == 0) {
        leader->tg_live_threads++;
        leader->tg_unreaped_siblings++;
        result = 0;
    }
    int wake_cpu = (result == 0)
        ? sched_pick_idle_cpu_for_thread(sibling) : -1;
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    if (result == 0) {
        sched_wake_idle_cpu_if_needed(wake_cpu);
    }
    return result;
}

int scheduler_add_group_thread(NevaThread* leader, NevaThread* sibling) {
    if (!leader || !sibling) return -1;
    scheduler_reap_if_near_limit();
    return scheduler_add_group_thread_no_reap(leader, sibling);
}

int scheduler_reserve_thread(void) {
    if (g_scheduler_active
        && sched_live_thread_count() >= (SCHED_MAX_THREADS - 8U)) {
        sched_reap_one_sync(NULL);
    }
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    uint32_t live_count = __atomic_load_n(&g_sched_counters.live_threads, __ATOMIC_RELAXED);
    int result = -1;
    if (live_count + reserved_thread_slots < SCHED_MAX_THREADS) {
        reserved_thread_slots++;
        result = 0;
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    return result;
}

int scheduler_add_reserved_thread(NevaThread* thread, int start_suspended) {
    if (!thread) return -1;
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    if (reserved_thread_slots == 0) {
        spinlock_release(&g_sched_lock);
        spinlock_irq_restore(flags);
        return -1;
    }
    reserved_thread_slots--;
    int result = scheduler_add_thread_locked(thread, start_suspended);
    int wake_cpu = (result == 0 && !start_suspended)
        ? sched_pick_idle_cpu_for_thread(thread) : -1;
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    if (result == 0 && !start_suspended) {
        sched_wake_idle_cpu_if_needed(wake_cpu);
    }
    return result;
}

void scheduler_cancel_thread_reservation(void) {
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    if (reserved_thread_slots > 0) reserved_thread_slots--;
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
}

NevaThread* scheduler_current_thread(void) {
    return cpulocal_current_thread();
}

void scheduler_return_safe_point(void) {
    // Reaping is handled asynchronously by kreaper; nothing to run inline here.
}

static inline int sched_thread_visible_locked(const NevaThread* t,
                                              int include_dying) {
    if (!t) return 0;
    ThreadState st = __atomic_load_n(&t->state, __ATOMIC_ACQUIRE);
    if (include_dying ? (st < THREAD_ZOMBIE) : (st < THREAD_DYING)) {
        return 1;
    }
    return t->thread_group_leader == NULL
        && __atomic_load_n(&t->tg_leader_exited_early, __ATOMIC_ACQUIRE) != 0U
        && __atomic_load_n(&t->tg_live_threads, __ATOMIC_ACQUIRE) > 0U
        && !__atomic_load_n(&t->tg_exiting, __ATOMIC_ACQUIRE);
}

// Find a thread by PID in O(1) via PID hash table and pin its lifecycle.
NevaThread* scheduler_find_by_pid(uint32_t pid) {
    if (pid == 0U) return NULL;
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    NevaThread* candidate = sched_lookup_pid_locked(pid);
    NevaThread* result = NULL;
    if (candidate
        && sched_thread_visible_locked(candidate, 0)
        && __atomic_load_n(&candidate->lifecycle_refs, __ATOMIC_RELAXED) < UINT16_MAX) {
        __atomic_fetch_add(&candidate->lifecycle_refs, 1U, __ATOMIC_ACQ_REL);
        result = candidate;
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    return result;
}

NevaStatus scheduler_thread_acquire(NevaThread* thread) {
    if (!thread) return NEVA_STATUS_INVALID_ARGUMENT;
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    NevaStatus status = NEVA_STATUS_NOT_FOUND;
    int32_t idx = thread->sched_index;
    if (idx >= 0 && idx < g_sched_thread_count && g_sched_threads[idx] == thread) {
        if (!sched_thread_visible_locked(thread, 0)) {
            status = NEVA_STATUS_CANCELLED;
        } else if (__atomic_load_n(&thread->lifecycle_refs, __ATOMIC_RELAXED)
                   >= UINT16_MAX) {
            status = NEVA_STATUS_LIMIT_REACHED;
        } else {
            __atomic_fetch_add(&thread->lifecycle_refs, 1U, __ATOMIC_ACQ_REL);
            status = NEVA_STATUS_OK;
        }
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    return status;
}

void scheduler_thread_release(NevaThread* thread) {
    sched_thread_unpin_ref(thread);
}

// Get a lifecycle-pinned thread by index (for system inspection / IPC scans).
NevaThread* scheduler_get_thread(int idx) {
    if (idx < 0 || idx >= SCHED_MAX_THREADS) return NULL;
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    NevaThread* result = NULL;
    if (idx < g_sched_thread_count && g_sched_threads[idx]
        && sched_thread_visible_locked(g_sched_threads[idx], 1)
        && __atomic_load_n(&g_sched_threads[idx]->lifecycle_refs, __ATOMIC_RELAXED)
               < UINT16_MAX) {
        result = g_sched_threads[idx];
        __atomic_fetch_add(&result->lifecycle_refs, 1U, __ATOMIC_ACQ_REL);
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    return result;
}

NevaThread* sched_parent_thread_locked(const NevaThread* child) {
    if (!child || child->parent_pid == 0U) return NULL;
    NevaThread* t = sched_lookup_pid_locked(child->parent_pid);
    if (t && (__atomic_load_n(&t->state, __ATOMIC_ACQUIRE) < THREAD_ZOMBIE
              || (t->tg_leader_exited_early && t->tg_live_threads > 0U))) {
        return t;
    }
    return NULL;
}

int sched_parent_alive_locked(const NevaThread* thread) {
    return sched_parent_thread_locked(thread) != NULL;
}

int sched_thread_handed_off(const NevaThread* thread) {
    return thread && __atomic_load_n(&thread->on_cpu, __ATOMIC_ACQUIRE) != 0U;
}

uint32_t sched_thread_owner_cpu(const NevaThread* thread) {
    if (!thread || __atomic_load_n(&thread->on_cpu, __ATOMIC_ACQUIRE) == 0U) {
        return THREAD_CPU_NONE;
    }
    uint32_t hint = __atomic_load_n(&thread->running_cpu, __ATOMIC_ACQUIRE);
    if (hint < g_cpu_count
        && __atomic_load_n(&g_cpu_locals[hint].current_thread, __ATOMIC_ACQUIRE) == thread) {
        return hint;
    }
    for (uint32_t cpu = 0; cpu < g_cpu_count; cpu++) {
        if (__atomic_load_n(&g_cpu_locals[cpu].current_thread, __ATOMIC_ACQUIRE) == thread) {
            return cpu;
        }
    }
    return THREAD_CPU_NONE;
}

void scheduler_get_cpu_stats(NevaCpuStatsV1* out) {
    if (!out) return;
    uint8_t* raw = (uint8_t*)out;
    for (size_t i = 0; i < sizeof(*out); i++) raw[i] = 0;

    out->magic = NEVA_CPU_STATS_MAGIC;
    out->version = NEVA_CPU_STATS_VERSION;
    out->size = (uint16_t)sizeof(*out);

    uint32_t cpus = sched_cpu_count_clamped();
    if (cpus > 8U) cpus = 8U;
    out->cpu_count = cpus;

    uint64_t now = timekeeping_monotonic_ns();
    for (uint32_t c = 0; c < cpus; c++) {
        const CpuSchedStats* st = &g_cpu_sched_stats[c];
        uint64_t busy = __atomic_load_n(&st->busy_ns, __ATOMIC_RELAXED);
        uint64_t idle = __atomic_load_n(&st->idle_ns, __ATOMIC_RELAXED);
        uint64_t last = __atomic_load_n(&st->last_state_ns, __ATOMIC_RELAXED);
        uint64_t csw = __atomic_load_n(&st->context_switches, __ATOMIC_RELAXED);
        if (last != 0 && now >= last) {
            uint64_t delta = now - last;
            if (__atomic_load_n(&g_cpu_locals[c].current_thread, __ATOMIC_RELAXED) != NULL) {
                busy += delta;
            } else {
                idle += delta;
            }
        }
        out->per_cpu_busy_ns[c] = busy;
        out->per_cpu_idle_ns[c] = idle;
        out->total_busy_ns += busy;
        out->total_idle_ns += idle;
        out->context_switches += csw;
    }

    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    for (int i = 0; i < g_sched_thread_count; i++) {
        const NevaThread* t = g_sched_threads[i];
        if (!t) continue;
        ThreadState st = __atomic_load_n(&t->state, __ATOMIC_RELAXED);
        if (st >= THREAD_ZOMBIE) continue;
        out->procs_total++;
        if (st == THREAD_RUNNING || st == THREAD_READY) {
            out->procs_running++;
        } else if (st == THREAD_BLOCKED || st == THREAD_STOPPED) {
            out->procs_blocked++;
        }
    }
    out->total_forks = __atomic_load_n(&g_sched_counters.total_forks, __ATOMIC_RELAXED);
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
}
