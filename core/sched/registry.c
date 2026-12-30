#include "sched_internal.h"
#include "arch_cpu.h"
#include "cpulocal.h"
#include "debug.h"
#include "irq_controller.h"
#include "system.h"
#include "timekeeping.h"

NevaThread* g_sched_threads[SCHED_MAX_THREADS];
CpuSchedStats g_cpu_sched_stats[MAX_CPUS];
int g_sched_thread_count = 0;
SpinLock g_sched_lock;
volatile int g_scheduler_active = 0;
uint32_t g_sched_idle_cpu_mask = 0;
int g_sched_timer_cpu = -1;
uint64_t g_sched_timer_deadline_ns = NEVA_DEADLINE_INFINITE;
uint64_t g_sched_next_wait_sequence = 1;

#define SCHED_HIGH_STREAK_LIMIT  4U
#define SCHED_AGING_THRESHOLD_NS 20000000ULL

static CpuRunqueue g_cpu_runqueues[MAX_CPUS];

static uint32_t sched_cpu_count_clamped(void) {
    if (g_cpu_count == 0U) return 1U;
    return (g_cpu_count > MAX_CPUS) ? MAX_CPUS : g_cpu_count;
}

static uint32_t sched_allowed_cpu_mask_locked(const NevaThread* thread) {
    uint32_t cpus = sched_cpu_count_clamped();
    uint32_t valid = (cpus >= 32U) ? UINT32_MAX : ((1U << cpus) - 1U);
    uint32_t allowed = (thread && thread->cpu_affinity_mask != 0U)
        ? (thread->cpu_affinity_mask & valid) : valid;
    return allowed != 0U ? allowed : 1U;
}

static uint32_t sched_select_target_cpu_locked(const NevaThread* thread) {
    uint32_t cpus = sched_cpu_count_clamped();
    uint32_t allowed = sched_allowed_cpu_mask_locked(thread);
    uint32_t best_cpu = (uint32_t)__builtin_ctz(allowed);
    uint32_t min_load = g_cpu_runqueues[best_cpu].count;

    for (uint32_t c = 0; c < cpus; c++) {
        if ((allowed & (1U << c)) == 0U) continue;
        if (g_cpu_runqueues[c].count < min_load) {
            min_load = g_cpu_runqueues[c].count;
            best_cpu = c;
        }
    }

    // Cache-sticky wakeup placement: keep thread on last_cpu if it is idle or
    // within one thread of the least-loaded allowed CPU.
    if (thread && thread->last_cpu < cpus
        && (allowed & (1U << thread->last_cpu)) != 0U) {
        uint32_t last = thread->last_cpu;
        if ((g_sched_idle_cpu_mask & (1U << last)) != 0U
            || g_cpu_runqueues[last].count <= min_load + 1U) {
            return last;
        }
    }

    uint32_t idle_allowed = allowed & g_sched_idle_cpu_mask;
    if (idle_allowed != 0U) {
        return (uint32_t)__builtin_ctz(idle_allowed);
    }
    return best_cpu;
}

void sched_runq_enqueue_locked(NevaThread* thread) {
    if (!thread || thread->state != THREAD_READY || thread->rq_queued) return;
    if (__atomic_load_n(&thread->on_cpu, __ATOMIC_ACQUIRE) != 0U) return;

    uint32_t prio = (uint32_t)thread->priority;
    if (prio >= THREAD_PRIORITY_COUNT) prio = THREAD_PRIORITY_LOW;
    uint32_t target_cpu = sched_select_target_cpu_locked(thread);
    CpuRunqueue* rq = &g_cpu_runqueues[target_cpu];

    thread->rq_prev = rq->tail[prio];
    thread->rq_next = NULL;
    if (rq->tail[prio]) rq->tail[prio]->rq_next = thread;
    else rq->head[prio] = thread;
    rq->tail[prio] = thread;
    rq->prio_mask |= (1U << prio);
    rq->count++;

    thread->rq_cpu = target_cpu;
    thread->rq_prio = (uint8_t)prio;
    thread->rq_queued = 1U;
    thread->rq_enqueued_ns = timekeeping_monotonic_ns();
}

void sched_runq_remove_locked(NevaThread* thread) {
    if (!thread || !thread->rq_queued) return;
    uint32_t cpu = thread->rq_cpu;
    uint32_t prio = thread->rq_prio;
    if (cpu < MAX_CPUS && prio < THREAD_PRIORITY_COUNT) {
        CpuRunqueue* rq = &g_cpu_runqueues[cpu];
        NevaThread* prev = thread->rq_prev;
        NevaThread* next = thread->rq_next;
        if (prev) prev->rq_next = next;
        else if (rq->head[prio] == thread) rq->head[prio] = next;
        if (next) next->rq_prev = prev;
        else if (rq->tail[prio] == thread) rq->tail[prio] = prev;
        if (!rq->head[prio]) rq->prio_mask &= ~(1U << prio);
        if (rq->count > 0U) rq->count--;
    }
    thread->rq_prev = NULL;
    thread->rq_next = NULL;
    thread->rq_cpu = THREAD_CPU_NONE;
    thread->rq_queued = 0U;
}

static NevaThread* sched_dequeue_local_locked(uint32_t cpu_id, uint64_t now_ns) {
    CpuRunqueue* rq = &g_cpu_runqueues[cpu_id];
    if (rq->prio_mask == 0U) return NULL;

    uint32_t prio = (uint32_t)__builtin_ctz(rq->prio_mask);
    if (prio == THREAD_PRIORITY_HIGH
        && (rq->prio_mask & (1U << THREAD_PRIORITY_LOW)) != 0U) {
        NevaThread* low_head = rq->head[THREAD_PRIORITY_LOW];
        int aged = low_head && now_ns >= low_head->rq_enqueued_ns
            && (now_ns - low_head->rq_enqueued_ns) >= SCHED_AGING_THRESHOLD_NS;
        if (rq->high_streak >= SCHED_HIGH_STREAK_LIMIT || aged) {
            prio = THREAD_PRIORITY_LOW;
        }
    }

    NevaThread* picked = rq->head[prio];
    if (!picked) return NULL;
    sched_runq_remove_locked(picked);
    if (prio == THREAD_PRIORITY_HIGH) rq->high_streak++;
    else rq->high_streak = 0U;
    return picked;
}

static NevaThread* sched_steal_from_cpu_locked(uint32_t victim_cpu,
                                               uint32_t thief_cpu) {
    CpuRunqueue* rq = &g_cpu_runqueues[victim_cpu];
    uint32_t mask = rq->prio_mask;
    uint32_t thief_bit = (thief_cpu < 32U) ? (1U << thief_cpu) : 0U;
    while (mask != 0U) {
        uint32_t prio = (uint32_t)__builtin_ctz(mask);
        mask &= ~(1U << prio);
        for (NevaThread* t = rq->head[prio]; t; t = t->rq_next) {
            if (t->cpu_affinity_mask == 0U
                || (t->cpu_affinity_mask & thief_bit) != 0U) {
                sched_runq_remove_locked(t);
                return t;
            }
        }
    }
    return NULL;
}

NevaThread* sched_dequeue_next_locked(uint32_t cpu_id) {
    if (cpu_id >= MAX_CPUS) cpu_id = 0U;
    uint64_t now_ns = timekeeping_monotonic_ns();
    NevaThread* local = sched_dequeue_local_locked(cpu_id, now_ns);
    if (local) return local;

    // Work-stealing load balancing: pick the busiest peer CPU with an eligible thread.
    uint32_t cpus = sched_cpu_count_clamped();
    if (cpus <= 1U) return NULL;
    uint32_t best_victim = THREAD_CPU_NONE;
    uint32_t best_count = 0U;
    for (uint32_t offset = 1U; offset < cpus; offset++) {
        uint32_t c = (cpu_id + offset) % cpus;
        if (g_cpu_runqueues[c].count > best_count) {
            best_count = g_cpu_runqueues[c].count;
            best_victim = c;
        }
    }
    if (best_victim != THREAD_CPU_NONE) {
        NevaThread* stolen = sched_steal_from_cpu_locked(best_victim, cpu_id);
        if (stolen) return stolen;
    }
    for (uint32_t offset = 1U; offset < cpus; offset++) {
        uint32_t c = (cpu_id + offset) % cpus;
        if (c == best_victim || g_cpu_runqueues[c].count == 0U) continue;
        NevaThread* stolen = sched_steal_from_cpu_locked(c, cpu_id);
        if (stolen) return stolen;
    }
    return NULL;
}

int sched_pick_idle_cpu_locked(void) {
    uint32_t mask = g_sched_idle_cpu_mask;
    if (mask == 0) return -1;
    uint32_t self = cpulocal_get()->cpu_id;
    uint32_t candidate = (self < 32U) ? (mask & ~(1U << self)) : mask;
    if (candidate == 0) return -1;
    uint32_t cpu = (uint32_t)__builtin_ctz(candidate);
    g_sched_idle_cpu_mask &= ~(1U << cpu);
    return (int)cpu;
}

int sched_pick_idle_cpu_for_thread_locked(const NevaThread* thread) {
    if (thread && thread->rq_queued && thread->rq_cpu < 32U) {
        CpuLocal* cl = cpulocal_get();
        uint32_t self = cl ? cl->cpu_id : THREAD_CPU_NONE;
        uint32_t bit = 1U << thread->rq_cpu;
        if (thread->rq_cpu != self && (g_sched_idle_cpu_mask & bit) != 0U) {
            g_sched_idle_cpu_mask &= ~bit;
            return (int)thread->rq_cpu;
        }
    }
    return sched_pick_idle_cpu_locked();
}

uint32_t sched_pick_idle_cpus_locked(uint32_t max_cpus) {
    if (max_cpus == 0U || g_sched_idle_cpu_mask == 0U) return 0U;
    uint32_t self = cpulocal_get()->cpu_id;
    uint32_t candidate = (self < 32U)
        ? (g_sched_idle_cpu_mask & ~(1U << self)) : g_sched_idle_cpu_mask;
    uint32_t selected = 0U;
    while (candidate != 0U && max_cpus > 0U) {
        uint32_t cpu = (uint32_t)__builtin_ctz(candidate);
        uint32_t bit = 1U << cpu;
        candidate &= ~bit;
        g_sched_idle_cpu_mask &= ~bit;
        selected |= bit;
        max_cpus--;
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

static uint32_t reserved_thread_slots = 0;
static uint32_t next_pid = 10;
static uint64_t g_total_forks = 0;

uint64_t scheduler_signal_state_lock(void) {
    return spinlock_acquire_irqsave(&g_sched_lock);
}

void scheduler_signal_state_unlock(uint64_t flags) {
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
}

void sched_make_runnable_locked(NevaThread* thread) {
    if (!thread) return;
    if (thread->state == THREAD_STOPPED) {
        thread->stop_resume_state = THREAD_READY;
    } else if (thread->state == THREAD_BLOCKED) {
        thread->state = THREAD_READY;
        sched_runq_enqueue_locked(thread);
    }
}

void sched_mark_blocked_locked(NevaThread* thread) {
    if (!thread) return;
    sched_runq_remove_locked(thread);
    if (thread->state == THREAD_STOPPED) {
        thread->stop_resume_state = THREAD_BLOCKED;
    } else {
        thread->state = THREAD_BLOCKED;
    }
}

uint32_t scheduler_alloc_pid(void) {
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    uint32_t pid = next_pid++;
    if (next_pid < 10) next_pid = 10;
    g_total_forks++;
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    return pid;
}

int scheduler_thread_count(void) {
    if (g_scheduler_active) sched_reap_deferred();
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    int count = 0;
    for (int i = 0; i < g_sched_thread_count; i++) {
        if (g_sched_threads[i]) count++;
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    return count;
}

static int scheduler_add_thread_locked(NevaThread* thread,
                                       int start_suspended) {
    int live_count = 0;
    for (int i = 0; i < g_sched_thread_count; i++) {
        if (g_sched_threads[i]) live_count++;
    }
    if ((uint32_t)live_count + reserved_thread_slots >= SCHED_MAX_THREADS) return -1;

    // Find a free slot (NULL entry) or append
    int slot = -1;
    for (int i = 0; i < g_sched_thread_count; i++) {
        if (g_sched_threads[i] == NULL) {
            slot = i;
            break;
        }
    }
    if (slot == -1 && g_sched_thread_count < SCHED_MAX_THREADS) {
        slot = g_sched_thread_count++;
    }
    if (slot < 0) return -1;

    thread->state = start_suspended ? THREAD_BLOCKED : THREAD_READY;
    thread->running_cpu = THREAD_CPU_NONE;
    thread->last_cpu = THREAD_CPU_NONE;
    thread->rq_cpu = THREAD_CPU_NONE;
    thread->rq_prev = NULL;
    thread->rq_next = NULL;
    thread->rq_enqueued_ns = 0;
    thread->on_cpu = 0;
    thread->rq_queued = 0;
    thread->rq_prio = 0;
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
    }
    sched_wait_reset_locked(thread);
    thread->sched_index = slot;
    g_sched_threads[slot] = thread;
    if (!start_suspended) {
        sched_runq_enqueue_locked(thread);
    }
    return 0;
}

int scheduler_add_thread(NevaThread* thread) {
    return scheduler_add_thread_mode(thread, 0);
}

int scheduler_add_thread_mode(NevaThread* thread, int start_suspended) {
    if (!thread) return -1;
    if (g_scheduler_active) sched_reap_deferred();
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    int result = scheduler_add_thread_locked(thread, start_suspended);
    if (result < 0) LOG_ERROR0("sched: no thread slots!\n");
    int wake_cpu = (result == 0 && !start_suspended)
        ? sched_pick_idle_cpu_for_thread_locked(thread) : -1;
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);

    // Wake any idle secondary CPUs so they can pick up the new thread
    if (result == 0 && !start_suspended) {
        arch_cpu_send_event();
        sched_wake_idle_cpu_if_needed(wake_cpu);
    }
    return result;
}

int scheduler_add_group_thread(NevaThread* leader, NevaThread* sibling) {
    if (!leader || !sibling) return -1;
    if (g_scheduler_active) sched_reap_deferred();
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    int result = -1;
    if (!leader->tg_exiting
        && (leader->state < THREAD_DYING || leader->tg_leader_exited_early)
        && leader->tg_live_threads > 0
        && scheduler_add_thread_locked(sibling, 0) == 0) {
        leader->tg_live_threads++;
        leader->tg_unreaped_siblings++;
        result = 0;
    }
    int wake_cpu = (result == 0)
        ? sched_pick_idle_cpu_for_thread_locked(sibling) : -1;
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    if (result == 0) {
        arch_cpu_send_event();
        sched_wake_idle_cpu_if_needed(wake_cpu);
    }
    return result;
}

int scheduler_reserve_thread(void) {
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    int live_count = 0;
    for (int i = 0; i < g_sched_thread_count; i++) {
        if (g_sched_threads[i]) live_count++;
    }
    int result = -1;
    if ((uint32_t)live_count + reserved_thread_slots < SCHED_MAX_THREADS) {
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
    // The consumed reservation makes this insertion infallible unless the
    // scheduler's own accounting is corrupt.
    int result = scheduler_add_thread_locked(thread, start_suspended);
    int wake_cpu = (result == 0 && !start_suspended)
        ? sched_pick_idle_cpu_for_thread_locked(thread) : -1;
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    if (result == 0 && !start_suspended) {
        arch_cpu_send_event();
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
    if (g_scheduler_active) sched_reap_deferred();
}

// Find a thread by PID and pin its lifecycle until scheduler_thread_release().
NevaThread* scheduler_find_by_pid(uint32_t pid) {
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    NevaThread* result = NULL;
    for (int i = 0; i < g_sched_thread_count; i++) {
        if (g_sched_threads[i] == NULL) continue;
        if (g_sched_threads[i]->id == pid && g_sched_threads[i]->state < THREAD_DYING
            && g_sched_threads[i]->lifecycle_refs != UINT16_MAX) {
            result = g_sched_threads[i];
            result->lifecycle_refs++;
            break;
        }
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    return result;
}

NevaStatus scheduler_thread_acquire(NevaThread* thread) {
    if (!thread) return NEVA_STATUS_INVALID_ARGUMENT;
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    NevaStatus status = NEVA_STATUS_NOT_FOUND;
    for (int i = 0; i < g_sched_thread_count; i++) {
        if (g_sched_threads[i] != thread) continue;
        if (thread->state >= THREAD_DYING) {
            status = NEVA_STATUS_CANCELLED;
        } else if (thread->lifecycle_refs == UINT16_MAX) {
            status = NEVA_STATUS_LIMIT_REACHED;
        } else {
            thread->lifecycle_refs++;
            status = NEVA_STATUS_OK;
        }
        break;
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    return status;
}

void scheduler_thread_release(NevaThread* thread) {
    if (!thread) return;
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    if (thread->lifecycle_refs > 0) thread->lifecycle_refs--;
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
}

// Get a lifecycle-pinned thread by index (for IPC scans).
NevaThread* scheduler_get_thread(int idx) {
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    NevaThread* result = NULL;
    if (idx >= 0 && idx < g_sched_thread_count && g_sched_threads[idx]
        && g_sched_threads[idx]->state < THREAD_ZOMBIE
        && g_sched_threads[idx]->lifecycle_refs != UINT16_MAX) {
        result = g_sched_threads[idx];
        result->lifecycle_refs++;
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    return result;
}

NevaThread* sched_parent_thread_locked(const NevaThread* child) {
    if (!child || child->parent_pid == 0) return NULL;
    for (int i = 0; i < g_sched_thread_count; i++) {
        NevaThread* t = g_sched_threads[i];
        if (t && t->id == child->parent_pid
            && (t->state < THREAD_ZOMBIE
                || (t->tg_leader_exited_early && t->tg_live_threads > 0U))) {
            return t;
        }
    }
    return NULL;
}

int sched_parent_alive_locked(const NevaThread* thread) {
    return sched_parent_thread_locked(thread) != NULL;
}

// O(1) handoff check: on_cpu is 1 while the thread is executing on a CPU or
// still unwinding its kernel stack as a CPU's retired_thread.
int sched_thread_handed_off_locked(const NevaThread* thread) {
    return thread && __atomic_load_n(&thread->on_cpu, __ATOMIC_ACQUIRE) != 0U;
}

// Return the CPU that still owns the thread's live exception stack. Thread
// state and CpuLocal ownership normally move together under g_sched_lock, but
// protocol wakeups can race the final syscall-to-scheduler handoff. Remote
// termination must use the ownership record as the authority: a stale RUNNING
// state with no owning CPU has nobody that can observe THREAD_DYING.
uint32_t sched_thread_owner_cpu_locked(const NevaThread* thread) {
    if (!thread || __atomic_load_n(&thread->on_cpu, __ATOMIC_ACQUIRE) == 0U) {
        return THREAD_CPU_NONE;
    }
    for (uint32_t cpu = 0; cpu < g_cpu_count; cpu++) {
        if (g_cpu_locals[cpu].current_thread == thread) return cpu;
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

    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    uint32_t cpus = g_cpu_count;
    if (cpus > MAX_CPUS) cpus = MAX_CPUS;
    if (cpus > 8U) cpus = 8U;
    out->cpu_count = cpus;

    uint64_t now = timekeeping_monotonic_ns();
    for (uint32_t c = 0; c < cpus; c++) {
        const CpuSchedStats* st = &g_cpu_sched_stats[c];
        uint64_t busy = st->busy_ns;
        uint64_t idle = st->idle_ns;
        if (st->last_state_ns != 0 && now >= st->last_state_ns) {
            uint64_t delta = now - st->last_state_ns;
            if (g_cpu_locals[c].current_thread != NULL) busy += delta;
            else idle += delta;
        }
        out->per_cpu_busy_ns[c] = busy;
        out->per_cpu_idle_ns[c] = idle;
        out->total_busy_ns += busy;
        out->total_idle_ns += idle;
        out->context_switches += st->context_switches;
    }

    for (int i = 0; i < g_sched_thread_count; i++) {
        const NevaThread* t = g_sched_threads[i];
        if (!t || t->state >= THREAD_ZOMBIE) continue;
        out->procs_total++;
        if (t->state == THREAD_RUNNING || t->state == THREAD_READY) {
            out->procs_running++;
        } else if (t->state == THREAD_BLOCKED || t->state == THREAD_STOPPED) {
            out->procs_blocked++;
        }
    }
    out->total_forks = g_total_forks;
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
}
