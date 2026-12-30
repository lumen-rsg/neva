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
    }
}

void sched_mark_blocked_locked(NevaThread* thread) {
    if (!thread) return;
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
        ? sched_pick_idle_cpu_locked() : -1;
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
    int wake_cpu = (result == 0) ? sched_pick_idle_cpu_locked() : -1;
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
        ? sched_pick_idle_cpu_locked() : -1;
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

// Find the highest-priority runnable thread, starting from `start` (inclusive).
// Only THREAD_READY threads are eligible; every other lifecycle state is skipped.
// Caller must hold g_sched_lock.
int sched_find_next_alive_locked(int start) {
    int best = -1;
    ThreadPriority best_pri = THREAD_PRIORITY_COUNT;

    for (int i = 0; i < g_sched_thread_count; i++) {
        int idx = (start + i) % g_sched_thread_count;
        if (g_sched_threads[idx] == NULL) continue;
        if (g_sched_threads[idx]->state != THREAD_READY) continue;
        // A CPU may have published this thread as READY while it is still
        // unwinding scheduler_switch() on the thread's kernel stack. Do not
        // resume that stack elsewhere until the old CPU crosses its next
        // deferred-reaper safe point.
        if (sched_thread_handed_off_locked(g_sched_threads[idx])) continue;
        if (g_sched_threads[idx]->priority < best_pri) {
            best_pri = g_sched_threads[idx]->priority;
            best = idx;
        }
    }
    return best;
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

int sched_thread_handed_off_locked(const NevaThread* thread) {
    for (uint32_t cpu = 0; cpu < g_cpu_count; cpu++) {
        if (g_cpu_locals[cpu].current_thread == thread
            || g_cpu_locals[cpu].retired_thread == thread) {
            return 1;
        }
    }
    return 0;
}

// Return the CPU that still owns the thread's live exception stack. Thread
// state and CpuLocal ownership normally move together under g_sched_lock, but
// protocol wakeups can race the final syscall-to-scheduler handoff. Remote
// termination must use the ownership record as the authority: a stale RUNNING
// state with no owning CPU has nobody that can observe THREAD_DYING.
uint32_t sched_thread_owner_cpu_locked(const NevaThread* thread) {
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
