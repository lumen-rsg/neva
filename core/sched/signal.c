#include "sched_internal.h"
#include "arch_cpu.h"
#include "audit_metrics.h"
#include "irq_controller.h"
#include "service_runtime.h"
#include "signal_runtime.h"
#include "timekeeping.h"

// All writers to signals.pending / signals.process_pending / signals.blocked
// hold g_sched_lock. Using 64-bit atomic load/store (instead of fetch_or/and)
// keeps MIPS32 link-clean while preserving acquire/release visibility on SMP.
static inline void signal_mask_set_locked(uint64_t* field, uint64_t bits) {
    uint64_t cur = __atomic_load_n(field, __ATOMIC_RELAXED);
    __atomic_store_n(field, cur | bits, __ATOMIC_RELEASE);
}

static inline void signal_mask_clear_locked(uint64_t* field, uint64_t bits) {
    uint64_t cur = __atomic_load_n(field, __ATOMIC_RELAXED);
    __atomic_store_n(field, cur & ~bits, __ATOMIC_RELEASE);
}

static inline int sched_group_alive_locked(const NevaThread* leader) {
    if (!leader || !leader->address_space || leader->tg_exiting) return 0;
    ThreadState st = __atomic_load_n(&leader->state, __ATOMIC_ACQUIRE);
    if (st < THREAD_DYING) return 1;
    return leader->tg_leader_exited_early != 0U
        && leader->tg_live_threads > 0U;
}

static NevaThread* sched_pick_signal_target_locked(NevaThread* leader,
                                                   int sig,
                                                   NevaThread* preferred) {
    if (!leader || sig <= 0 || sig >= NSIG) return NULL;
    uint64_t bit = 1ULL << (unsigned int)sig;
    if (preferred && preferred->tgid == leader->id
        && __atomic_load_n(&preferred->state, __ATOMIC_ACQUIRE) < THREAD_DYING
        && (__atomic_load_n(&preferred->signals.blocked, __ATOMIC_ACQUIRE) & bit) == 0ULL
        && !__atomic_load_n(&preferred->signals.in_signal, __ATOMIC_ACQUIRE)) {
        return preferred;
    }
    if (leader != preferred
        && __atomic_load_n(&leader->state, __ATOMIC_ACQUIRE) < THREAD_DYING
        && (__atomic_load_n(&leader->signals.blocked, __ATOMIC_ACQUIRE) & bit) == 0ULL
        && !__atomic_load_n(&leader->signals.in_signal, __ATOMIC_ACQUIRE)) {
        return leader;
    }
    for (int i = 0; i < g_sched_thread_count; i++) {
        NevaThread* member = g_sched_threads[i];
        if (!member || member == preferred || member == leader
            || member->tgid != leader->id) {
            continue;
        }
        if (__atomic_load_n(&member->state, __ATOMIC_ACQUIRE) < THREAD_DYING
            && (__atomic_load_n(&member->signals.blocked, __ATOMIC_ACQUIRE) & bit) == 0ULL
            && !__atomic_load_n(&member->signals.in_signal, __ATOMIC_ACQUIRE)) {
            return member;
        }
    }
    return NULL;
}

static void sched_interrupt_for_signal_locked(NevaThread* thread,
                                              int deliverable,
                                              PagerRequestWaiter** pager_out,
                                              int* woke_cpu_out,
                                              int* need_resched_out) {
    if (!thread || deliverable <= 0 || deliverable >= NSIG) return;
    NevaThread* leader = thread_process_leader(thread);

    spinlock_acquire(&thread->state_lock);
    ThreadState st = thread->state;
    BlockReason reason = thread->wait.reason;
    spinlock_release(&thread->state_lock);

    if (st == THREAD_RUNNING) {
        uint32_t owner_cpu = sched_thread_owner_cpu(thread);
        CpuLocal* local = cpulocal_get();
        if (owner_cpu != THREAD_CPU_NONE
            && (!local || owner_cpu != local->cpu_id)) {
            if (need_resched_out) *need_resched_out = 1;
        }
        return;
    }

    if (st == THREAD_BLOCKED
        || (st == THREAD_STOPPED && reason != BLOCK_REASON_NONE)) {
        PagerRequestWaiter* pw = NULL;
        if (reason == BLOCK_REASON_EVENT
            || reason == BLOCK_REASON_EVENT_ANY
            || reason == BLOCK_REASON_FUTEX
            || reason == BLOCK_REASON_SIGNAL
            || reason == BLOCK_REASON_CHILD) {
            if (reason == BLOCK_REASON_EVENT
                || reason == BLOCK_REASON_EVENT_ANY) {
                audit_metric_add(AUDIT_METRIC_EVENT_WAKE_INTERRUPTED, 1);
            }
            pw = sched_wait_cancel_sched_locked(
                thread, NEVA_STATUS_INTERRUPTED, 1);
            if (__atomic_load_n(&thread->state, __ATOMIC_ACQUIRE) == THREAD_READY
                && woke_cpu_out) {
                *woke_cpu_out = sched_pick_idle_cpu_for_thread(thread);
            }
        } else if (__atomic_load_n(&leader->signals.handlers[deliverable],
                                   __ATOMIC_ACQUIRE) == SIG_DFL
                   || (reason != BLOCK_REASON_IPC_CALL
                       && reason != BLOCK_REASON_IPC_RECEIVE
                       && reason != BLOCK_REASON_IPC_ASYNC)) {
            pw = sched_wait_cancel_sched_locked(thread, NEVA_STATUS_OK, 1);
            if (__atomic_load_n(&thread->state, __ATOMIC_ACQUIRE) == THREAD_READY
                && woke_cpu_out) {
                *woke_cpu_out = sched_pick_idle_cpu_for_thread(thread);
            }
        }
        if (pw && pager_out) *pager_out = pw;
    }
}

void sched_notify_sigchld_locked(NevaThread* child) {
    NevaThread* leader = sched_lookup_pid_locked(child->parent_pid);
    if (!leader || !sched_group_alive_locked(leader)) return;
    if (__atomic_load_n(&leader->signals.handlers[SIGCHLD], __ATOMIC_ACQUIRE) == SIG_IGN) {
        return;
    }

    NevaThread* target = sched_pick_signal_target_locked(leader, SIGCHLD, leader);
    if (!target) {
        // All live threads currently block SIGCHLD; record on leader process_pending.
        signal_mask_set_locked(&leader->signals.process_pending,
                               1ULL << SIGCHLD);
        return;
    }

    // Publish pending SIGCHLD under target->state_lock so concurrent
    // lock-free-of-g_sched_lock futex_wait / event_wait cannot miss it.
    spinlock_acquire(&target->state_lock);
    signal_mask_set_locked(&leader->signals.process_pending, 1ULL << SIGCHLD);
    uint64_t blocked = __atomic_load_n(&target->signals.blocked, __ATOMIC_ACQUIRE);
    int in_sig = __atomic_load_n(&target->signals.in_signal, __ATOMIC_ACQUIRE);
    BlockReason reason = target->wait.reason;
    spinlock_release(&target->state_lock);

    if ((blocked & (1ULL << SIGCHLD)) == 0ULL
        && !in_sig
        && __atomic_load_n(&leader->signals.handlers[SIGCHLD], __ATOMIC_ACQUIRE) != SIG_DFL
        && (reason == BLOCK_REASON_SIGNAL
            || reason == BLOCK_REASON_EVENT
            || reason == BLOCK_REASON_EVENT_ANY)) {
        (void)sched_wait_cancel_sched_locked(target, NEVA_STATUS_INTERRUPTED, 1);
        if (__atomic_load_n(&target->state, __ATOMIC_ACQUIRE) == THREAD_READY) {
            sched_wake_idle_cpu_if_needed(sched_pick_idle_cpu_for_thread(target));
        }
    }
}

int sched_deliverable_signal_locked(const NevaThread* thread) {
    if (!thread || __atomic_load_n(&thread->signals.in_signal, __ATOMIC_ACQUIRE)) {
        return 0;
    }
    const NevaThread* leader = thread->thread_group_leader
        ? thread->thread_group_leader : thread;
    uint64_t pending = (__atomic_load_n(&thread->signals.pending, __ATOMIC_ACQUIRE)
        | __atomic_load_n(&leader->signals.process_pending, __ATOMIC_ACQUIRE))
        & ~__atomic_load_n(&thread->signals.blocked, __ATOMIC_ACQUIRE);
    pending &= ~1ULL; // Signal 0 is invalid.
    if (__builtin_expect(pending == 0ULL, 1)) return 0;

    while (pending != 0ULL) {
        int signal_number = __builtin_ctzll(pending);
        pending &= pending - 1ULL;
        if (signal_number >= NSIG) break;
        sighandler_t h = __atomic_load_n(
            &leader->signals.handlers[signal_number], __ATOMIC_ACQUIRE);
        if (h == SIG_IGN) continue;
        if (h == SIG_DFL
            && (signal_number == SIGCHLD || signal_number == SIGCONT
                || signal_number == SIGWINCH)) {
            continue;
        }
        return signal_number;
    }
    return 0;
}

void scheduler_signal_action(NevaThread* thread, int sig, sighandler_t handler,
                             uint64_t mask, int update, TrapFrame* frame) {
    NevaThread* leader = thread_process_leader(thread);
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    frame->x[0] = (uintptr_t)leader->signals.handlers[sig];
    frame->x[1] = leader->signals.handler_masks[sig];
    if (update) {
        __atomic_store_n(&leader->signals.handlers[sig], handler, __ATOMIC_RELEASE);
        leader->signals.handler_masks[sig] = mask & NEVA_SIGNAL_MASK_ALL;
        if (handler == SIG_IGN) {
            uint64_t bit = 1ULL << (unsigned int)sig;
            signal_mask_clear_locked(&leader->signals.process_pending, bit);
            for (int i = 0; i < g_sched_thread_count; i++) {
                NevaThread* member = g_sched_threads[i];
                if (member && member->tgid == leader->id) {
                    signal_mask_clear_locked(&member->signals.pending, bit);
                }
            }
        }
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
}

uint64_t scheduler_signal_mask(NevaThread* thread, int operation, uint64_t mask) {
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    NevaThread* leader = thread_process_leader(thread);
    spinlock_acquire(&thread->state_lock);
    uint64_t old = thread->signals.blocked;
    uint64_t next = old;
    mask &= NEVA_SIGNAL_MASK_ALL;
    if (operation == 0) next |= mask;
    if (operation == 1) next &= ~mask;
    if (operation == 2) next = mask;
    __atomic_store_n(&thread->signals.blocked, next, __ATOMIC_RELEASE);
    uint64_t stops = (thread->signals.pending | leader->signals.process_pending)
        & ~next
        & ((1ULL << SIGTSTP) | (1ULL << SIGTTIN) | (1ULL << SIGTTOU));
    spinlock_release(&thread->state_lock);

    int changed = 0;
    for (int sig = SIGTSTP; sig <= SIGTTOU; sig++) {
        uint64_t bit = 1ULL << (unsigned int)sig;
        if ((stops & bit) != 0ULL
            && __atomic_load_n(&leader->signals.handlers[sig], __ATOMIC_ACQUIRE) == SIG_DFL) {
            if (sched_apply_job_signal_locked(thread, sig, 0, &changed) == NEVA_STATUS_OK) {
                signal_mask_clear_locked(&thread->signals.pending, bit);
                signal_mask_clear_locked(&leader->signals.process_pending, bit);
            }
            break;
        }
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    if (changed) {
        service_process_signal_state(leader);
        irq_controller_send_reschedule();
    }
    return old;
}

int scheduler_signal_suspend(NevaThread* thread, uint64_t mask, TrapFrame* frame) {
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    spinlock_acquire(&thread->state_lock);
    frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_INTERRUPTED;
    if (thread->signals.in_signal || thread->wait.reason != BLOCK_REASON_NONE) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_STATE;
        spinlock_release(&thread->state_lock);
        spinlock_release(&g_sched_lock);
        spinlock_irq_restore(flags);
        return 0;
    }
    if (!thread->signals.suspended_mask) {
        thread->signals.suspend_mask = thread->signals.blocked;
    }
    thread->signals.suspended_mask = 1;
    __atomic_store_n(&thread->signals.blocked,
                     mask & NEVA_SIGNAL_MASK_ALL, __ATOMIC_RELEASE);
    int blocked = !sched_deliverable_signal_locked(thread);
    if (blocked) {
        thread->wait.reason = BLOCK_REASON_SIGNAL;
        thread->wait.deadline_ns = NEVA_DEADLINE_INFINITE;
        sched_mark_blocked_state_locked(thread);
    }
    spinlock_release(&thread->state_lock);
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    return blocked;
}

uint64_t scheduler_signal_pending(NevaThread* thread) {
    if (!thread) return 0ULL;
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    NevaThread* leader = thread_process_leader(thread);
    uint64_t pending = (__atomic_load_n(&thread->signals.pending, __ATOMIC_ACQUIRE)
        | __atomic_load_n(&leader->signals.process_pending, __ATOMIC_ACQUIRE))
        & ~1ULL;
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    return pending;
}

static int signal_stops_by_default(const NevaThread* thread,
                                   int signal_number) {
    if (signal_number == SIGSTOP) return 1;
    if (signal_number != SIGTSTP && signal_number != SIGTTIN
        && signal_number != SIGTTOU) return 0;
    const NevaThread* leader = thread->thread_group_leader
        ? thread->thread_group_leader : thread;
    if (__atomic_load_n(&leader->signals.handlers[signal_number],
                        __ATOMIC_ACQUIRE) != SIG_DFL) {
        return 0;
    }
    uint64_t bit = 1ULL << (unsigned int)signal_number;
    if (__atomic_load_n(&thread->state, __ATOMIC_ACQUIRE) < THREAD_DYING) {
        if ((__atomic_load_n(&thread->signals.blocked, __ATOMIC_ACQUIRE) & bit) == 0ULL) {
            return 1;
        }
        if (leader->tg_live_threads <= 1U) return 0;
    }
    for (int i = 0; i < g_sched_thread_count; i++) {
        const NevaThread* member = g_sched_threads[i];
        if (!member || member->tgid != leader->id) continue;
        if (__atomic_load_n(&member->state, __ATOMIC_ACQUIRE) < THREAD_DYING
            && (__atomic_load_n(&member->signals.blocked, __ATOMIC_ACQUIRE) & bit) == 0ULL) {
            return 1;
        }
    }
    return 0;
}

static int sched_group_has_stopped_member_locked(const NevaThread* leader) {
    if (!leader) return 0;
    if (__atomic_load_n(&leader->state, __ATOMIC_ACQUIRE) == THREAD_STOPPED) {
        return 1;
    }
    if (leader->tg_live_threads <= 1U && !leader->tg_leader_exited_early) {
        return 0;
    }
    for (int i = 0; i < g_sched_thread_count; i++) {
        const NevaThread* member = g_sched_threads[i];
        if (member && member->tgid == leader->id
            && __atomic_load_n(&member->state, __ATOMIC_ACQUIRE) == THREAD_STOPPED) {
            return 1;
        }
    }
    return 0;
}

static int sched_group_has_unstopped_member_locked(const NevaThread* leader) {
    if (!leader) return 0;
    ThreadState lst = __atomic_load_n(&leader->state, __ATOMIC_ACQUIRE);
    if (lst < THREAD_DYING && lst != THREAD_STOPPED) return 1;
    if (leader->tg_live_threads <= 1U && !leader->tg_leader_exited_early) {
        return 0;
    }
    for (int i = 0; i < g_sched_thread_count; i++) {
        const NevaThread* member = g_sched_threads[i];
        if (!member || member->tgid != leader->id) continue;
        ThreadState st = __atomic_load_n(&member->state, __ATOMIC_ACQUIRE);
        if (st < THREAD_DYING && st != THREAD_STOPPED) return 1;
    }
    return 0;
}

// Caller holds g_sched_lock (Level 1) and does NOT hold thread->state_lock.
NevaStatus sched_apply_job_signal_locked(NevaThread* thread,
                                         int signal_number,
                                         int capacity_checked,
                                         int* changed_out) {
    *changed_out = 0;
    NevaThread* leader = thread_process_leader(thread);
    if (!sched_group_alive_locked(leader)) {
        return NEVA_STATUS_STALE;
    }
    uint64_t stop_bits = (1ULL << SIGSTOP) | (1ULL << SIGTSTP)
        | (1ULL << SIGTTIN) | (1ULL << SIGTTOU);

    if (signal_number == SIGCONT) {
        signal_mask_clear_locked(&leader->signals.process_pending, stop_bits);
        int any_stopped = sched_group_has_stopped_member_locked(leader);
        if (any_stopped && !capacity_checked
            && !sched_transition_report_capacity_locked(leader)) {
            return NEVA_STATUS_LIMIT_REACHED;
        }

        uint64_t now_ns = 0ULL;
        int was_stopped = 0;
        for (int i = 0; i < g_sched_thread_count; i++) {
            NevaThread* member = g_sched_threads[i];
            if (!member || member->tgid != leader->id) continue;
            if (__atomic_load_n(&member->state, __ATOMIC_ACQUIRE) >= THREAD_DYING) {
                continue;
            }
            spinlock_acquire(&member->state_lock);
            signal_mask_clear_locked(&member->signals.pending, stop_bits);
            if (member->state == THREAD_STOPPED) {
                was_stopped = 1;
                ThreadState restored = member->stop_resume_state;
                if (restored == THREAD_RUNNING || restored == THREAD_STOPPED) {
                    restored = THREAD_READY;
                }
                __atomic_store_n(&member->state, restored, __ATOMIC_RELEASE);
                if (restored == THREAD_READY) {
                    if (now_ns == 0ULL && member->priority == THREAD_PRIORITY_LOW) {
                        now_ns = timekeeping_monotonic_ns();
                    }
                    sched_runq_enqueue_state_locked(member, now_ns);
                }
            }
            spinlock_release(&member->state_lock);
        }

        sighandler_t handler = __atomic_load_n(
            &leader->signals.handlers[SIGCONT], __ATOMIC_ACQUIRE);
        if (handler != SIG_DFL && handler != SIG_IGN) {
            NevaThread* target = sched_pick_signal_target_locked(
                leader, SIGCONT, thread);
            if (target) {
                spinlock_acquire(&target->state_lock);
                signal_mask_set_locked(&leader->signals.process_pending,
                                       1ULL << SIGCONT);
                spinlock_release(&target->state_lock);
            } else {
                signal_mask_set_locked(&leader->signals.process_pending,
                                       1ULL << SIGCONT);
            }
        }

        if (was_stopped) {
            uint64_t sequence = service_process_record_transition(
                leader, NEVA_PROCESS_RUNNING,
                NEVA_PROCESS_TRANSITION_CONTINUED);
            sched_enqueue_transition_report_locked(
                leader, WAIT_KIND_CONTINUED, SIGCONT, sequence);
            *changed_out = 1;
        }
        return NEVA_STATUS_OK;
    }

    if (signal_stops_by_default(thread, signal_number)) {
        uint64_t bit = 1ULL << (unsigned int)signal_number;
        if (signal_number != SIGSTOP
            && __atomic_load_n(&leader->service_group_orphaned, __ATOMIC_ACQUIRE)) {
            signal_mask_clear_locked(&leader->signals.process_pending, bit);
            for (int i = 0; i < g_sched_thread_count; i++) {
                NevaThread* member = g_sched_threads[i];
                if (member && member->tgid == leader->id) {
                    signal_mask_clear_locked(&member->signals.pending, bit);
                }
            }
            return NEVA_STATUS_OK;
        }

        signal_mask_clear_locked(&leader->signals.process_pending,
                                 1ULL << SIGCONT);
        if (!sched_group_has_unstopped_member_locked(leader)) {
            return NEVA_STATUS_OK;
        }
        if (!capacity_checked && !sched_transition_report_capacity_locked(leader)) {
            return NEVA_STATUS_LIMIT_REACHED;
        }
        signal_mask_clear_locked(&leader->signals.process_pending, bit);

        int stopped_any = 0;
        for (int i = 0; i < g_sched_thread_count; i++) {
            NevaThread* member = g_sched_threads[i];
            if (!member || member->tgid != leader->id) continue;
            if (__atomic_load_n(&member->state, __ATOMIC_ACQUIRE) >= THREAD_DYING) {
                continue;
            }
            spinlock_acquire(&member->state_lock);
            signal_mask_clear_locked(&member->signals.pending,
                                     (1ULL << SIGCONT) | bit);
            if (member->state < THREAD_DYING && member->state != THREAD_STOPPED) {
                member->stop_resume_state = member->state == THREAD_RUNNING
                    ? THREAD_READY : member->state;
                sched_runq_remove_state_locked(member);
                __atomic_store_n(&member->state, THREAD_STOPPED, __ATOMIC_RELEASE);
                stopped_any = 1;
            }
            spinlock_release(&member->state_lock);
        }

        if (stopped_any) {
            uint64_t sequence = service_process_record_transition(
                leader, NEVA_PROCESS_STOPPED,
                NEVA_PROCESS_TRANSITION_STOPPED);
            sched_enqueue_transition_report_locked(
                leader, WAIT_KIND_STOPPED, signal_number, sequence);
            *changed_out = 1;
        }
        return NEVA_STATUS_OK;
    }

    if (__atomic_load_n(&leader->signals.handlers[signal_number],
                        __ATOMIC_ACQUIRE) == SIG_IGN) {
        return NEVA_STATUS_OK;
    }
    uint64_t bit = 1ULL << (unsigned int)signal_number;
    NevaThread* target = sched_pick_signal_target_locked(
        leader, signal_number, thread);
    if (target) {
        spinlock_acquire(&target->state_lock);
        signal_mask_set_locked(&leader->signals.process_pending, bit);
        spinlock_release(&target->state_lock);
    } else {
        signal_mask_set_locked(&leader->signals.process_pending, bit);
    }
    return NEVA_STATUS_OK;
}

static int scheduler_signal_thread_mode(NevaThread* thread, int signal_number,
                                        int mandatory) {
    if (!thread || thread->address_space == NULL
        || signal_number <= 0 || signal_number >= NSIG) {
        return -1;
    }
    NevaThread* leader = thread_process_leader(thread);
    if (signal_number == SIGKILL) {
        return scheduler_request_signal_kill(leader->id, signal_number);
    }

    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    if (!sched_group_alive_locked(leader)) {
        spinlock_release(&g_sched_lock);
        spinlock_irq_restore(flags);
        return -1;
    }
    int changed = 0;
    int ordinary = !signal_stops_by_default(thread, signal_number);
    NevaStatus status = sched_apply_job_signal_locked(
        thread, signal_number, mandatory, &changed);
    PagerRequestWaiter* pager_waiter = NULL;
    int woke_idle = -1;
    int need_resched = 0;

    if (status == NEVA_STATUS_OK && ordinary) {
        NevaThread* wake_target = sched_pick_signal_target_locked(
            leader, signal_number, thread);
        if (wake_target) {
            int deliverable = sched_deliverable_signal_locked(wake_target);
            if (deliverable) {
                sched_interrupt_for_signal_locked(
                    wake_target, deliverable, &pager_waiter, &woke_idle,
                    &need_resched);
            }
        }
    }
    if (status == NEVA_STATUS_OK && changed && woke_idle < 0) {
        for (int i = 0; i < g_sched_thread_count; i++) {
            NevaThread* member = g_sched_threads[i];
            if (member && member->tgid == leader->id
                && __atomic_load_n(&member->state, __ATOMIC_ACQUIRE) == THREAD_READY) {
                woke_idle = sched_pick_idle_cpu_for_thread(member);
                break;
            }
        }
    }

    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    sched_finish_pager_wait_cancel(pager_waiter);
    if (changed) service_process_signal_state(leader);
    if (status == NEVA_STATUS_OK) {
        if (changed || need_resched) irq_controller_send_reschedule();
        sched_wake_idle_cpu_if_needed(woke_idle);
        return 0;
    }
    return (int)status;
}

int scheduler_signal_thread(NevaThread* thread, int signal_number) {
    return scheduler_signal_thread_mode(thread, signal_number, 0);
}

int scheduler_signal_specific_thread(NevaThread* thread, int signal_number) {
    if (!thread || thread->address_space == NULL
        || signal_number <= 0 || signal_number >= NSIG) {
        return (int)NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaThread* leader = thread_process_leader(thread);
    if (signal_number == SIGKILL) {
        return scheduler_request_signal_kill(leader->id, signal_number);
    }

    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    if (__atomic_load_n(&thread->state, __ATOMIC_ACQUIRE) >= THREAD_DYING) {
        spinlock_release(&g_sched_lock);
        spinlock_irq_restore(flags);
        return (int)NEVA_STATUS_NOT_FOUND;
    }

    int changed = 0;
    NevaStatus status = NEVA_STATUS_OK;
    PagerRequestWaiter* pager_waiter = NULL;
    int woke_idle = -1;
    int need_resched = 0;

    if (signal_number == SIGCONT || signal_stops_by_default(thread, signal_number)) {
        status = sched_apply_job_signal_locked(thread, signal_number, 0, &changed);
    } else {
        if (__atomic_load_n(&leader->signals.handlers[signal_number],
                            __ATOMIC_ACQUIRE) != SIG_IGN) {
            spinlock_acquire(&thread->state_lock);
            signal_mask_set_locked(&thread->signals.pending,
                                   1ULL << (unsigned int)signal_number);
            spinlock_release(&thread->state_lock);
        }
    }

    if (status == NEVA_STATUS_OK) {
        int deliverable = sched_deliverable_signal_locked(thread);
        if (deliverable) {
            sched_interrupt_for_signal_locked(
                thread, deliverable, &pager_waiter, &woke_idle, &need_resched);
        }
    }
    if (status == NEVA_STATUS_OK && changed && woke_idle < 0
        && __atomic_load_n(&thread->state, __ATOMIC_ACQUIRE) == THREAD_READY) {
        woke_idle = sched_pick_idle_cpu_for_thread(thread);
    }

    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    sched_finish_pager_wait_cancel(pager_waiter);
    if (changed) service_process_signal_state(leader);
    if (status == NEVA_STATUS_OK) {
        if (changed || need_resched) irq_controller_send_reschedule();
        sched_wake_idle_cpu_if_needed(woke_idle);
        return 0;
    }
    return (int)status;
}

void scheduler_signal_orphaned(NevaThread* thread) {
    (void)scheduler_signal_thread_mode(thread, SIGHUP, 0);
    (void)scheduler_signal_thread_mode(thread, SIGCONT, 1);
}

NevaStatus scheduler_signal_process_group(NevaThread* const* members,
                                          uint32_t member_count,
                                          int signal_number, uint32_t unmasked_member_pid,
                                          int orphaned_terminal_access) {
    if ((member_count > 0 && !members) || member_count > SCHED_MAX_THREADS
        || signal_number <= 0 || signal_number >= NSIG
        || (unmasked_member_pid && signal_number == SIGKILL)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (signal_number == SIGKILL) {
        for (uint32_t i = 0; i < member_count; i++) {
            if (!members[i] || members[i]->address_space == NULL) {
                return NEVA_STATUS_ACCESS_DENIED;
            }
            if (scheduler_request_signal_kill(
                    thread_process_leader(members[i])->id, SIGKILL) < 0) {
                return NEVA_STATUS_STALE;
            }
        }
        return NEVA_STATUS_OK;
    }

    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    NevaStatus status = NEVA_STATUS_OK;
    if (unmasked_member_pid) {
        status = NEVA_STATUS_ACCESS_DENIED;
        for (uint32_t i = 0; i < member_count; i++) {
            NevaThread* leader = members[i] ? thread_process_leader(members[i]) : NULL;
            if (!leader || leader->id != unmasked_member_pid) continue;
            status = !sched_group_alive_locked(leader)
                ? NEVA_STATUS_STALE
                : signal_generation_suppressed(&leader->signals, signal_number)
                ? NEVA_STATUS_WOULD_BLOCK : NEVA_STATUS_OK;
            break;
        }
        if (status == NEVA_STATUS_OK && orphaned_terminal_access) status = NEVA_STATUS_IO;
        if (status != NEVA_STATUS_OK) {
            spinlock_release(&g_sched_lock);
            spinlock_irq_restore(flags);
            return status;
        }
    }
    for (uint32_t i = 0; i < member_count; i++) {
        NevaThread* thread = members[i];
        NevaThread* leader = thread ? thread_process_leader(thread) : NULL;
        if (!leader || leader->address_space == NULL
            || !sched_group_alive_locked(leader)) {
            status = (leader && leader->address_space == NULL)
                ? NEVA_STATUS_ACCESS_DENIED : NEVA_STATUS_STALE;
            break;
        }
        int transitions = signal_number == SIGCONT
            ? sched_group_has_stopped_member_locked(leader)
            : signal_stops_by_default(leader, signal_number)
                  && sched_group_has_unstopped_member_locked(leader)
                  && (signal_number == SIGSTOP
                      || !__atomic_load_n(&leader->service_group_orphaned, __ATOMIC_ACQUIRE));
        if (transitions && !sched_transition_report_capacity_locked(leader)) {
            status = NEVA_STATUS_LIMIT_REACHED;
            break;
        }
    }

    uint64_t changed_bits[(SCHED_MAX_THREADS + 63U) / 64U] = { 0 };
    PagerRequestWaiter* pager_waiters[SCHED_PAGER_WAITERS_MAX] = { 0 };
    uint32_t waiter_count = 0U;
    uint32_t woken_count = 0U;
    int need_resched = 0;
    if (status == NEVA_STATUS_OK) {
        for (uint32_t i = 0; i < member_count; i++) {
            NevaThread* leader = thread_process_leader(members[i]);
            int member_changed = 0;
            int ordinary = !signal_stops_by_default(leader, signal_number);
            status = sched_apply_job_signal_locked(
                leader, signal_number, 1, &member_changed);
            if (status == NEVA_STATUS_OK && ordinary) {
                NevaThread* wake_target = sched_pick_signal_target_locked(
                    leader, signal_number, leader);
                if (wake_target) {
                    int deliverable = sched_deliverable_signal_locked(wake_target);
                    if (deliverable) {
                        PagerRequestWaiter* pw = NULL;
                        int woke_cpu = -1;
                        sched_interrupt_for_signal_locked(
                            wake_target, deliverable, &pw, &woke_cpu,
                            &need_resched);
                        if (pw && waiter_count < SCHED_PAGER_WAITERS_MAX) {
                            pager_waiters[waiter_count++] = pw;
                        }
                        if (__atomic_load_n(&wake_target->state, __ATOMIC_ACQUIRE)
                            == THREAD_READY) {
                            woken_count++;
                        }
                    }
                }
            }
            if (member_changed) {
                changed_bits[i >> 6] |= (1ULL << (i & 63U));
                if (signal_number == SIGCONT) {
                    woken_count++;
                }
            }
            if (status != NEVA_STATUS_OK) break;
        }
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    for (uint32_t i = 0; i < waiter_count; i++) {
        sched_finish_pager_wait_cancel(pager_waiters[i]);
    }
    if (status != NEVA_STATUS_OK) return status;

    int reschedule = need_resched;
    for (uint32_t i = 0; i < member_count; i++) {
        if ((changed_bits[i >> 6] & (1ULL << (i & 63U))) == 0) continue;
        service_process_signal_state(thread_process_leader(members[i]));
        reschedule = 1;
    }
    if (reschedule) irq_controller_send_reschedule();
    if (woken_count > 0U) {
        uint32_t wake_mask = sched_pick_idle_cpus(woken_count > 32U ? 32U : woken_count);
        sched_wake_idle_cpus_if_needed(wake_mask);
    }
    return NEVA_STATUS_OK;
}
