#include "sched_internal.h"
#include "arch_cpu.h"
#include "audit_metrics.h"
#include "irq_controller.h"
#include "service_runtime.h"
#include "signal_runtime.h"
#include "timekeeping.h"

void sched_notify_sigchld_locked(NevaThread* child) {
    NevaThread* leader = sched_lookup_pid_locked(child->parent_pid);
    if (!leader) return;
    if (__atomic_load_n(&leader->signals.handlers[SIGCHLD], __ATOMIC_ACQUIRE) == SIG_IGN) {
        return;
    }

    NevaThread* target = (__atomic_load_n(&leader->state, __ATOMIC_ACQUIRE) < THREAD_DYING)
        ? leader : NULL;
    if (!target && leader->tg_leader_exited_early && leader->tg_live_threads > 0U) {
        for (int index = 0; index < g_sched_thread_count; index++) {
            NevaThread* member = g_sched_threads[index];
            if (member && member->tgid == leader->id
                && __atomic_load_n(&member->state, __ATOMIC_ACQUIRE) < THREAD_DYING) {
                target = member;
                break;
            }
        }
    }
    if (!target) return;

    // Publish pending SIGCHLD under target->state_lock so concurrent
    // lock-free-of-g_sched_lock futex_wait / event_wait cannot miss it.
    spinlock_acquire(&target->state_lock);
    __atomic_fetch_or(&target->signals.pending, 1U << SIGCHLD, __ATOMIC_RELEASE);
    uint32_t blocked = __atomic_load_n(&target->signals.blocked, __ATOMIC_ACQUIRE);
    int in_sig = __atomic_load_n(&target->signals.in_signal, __ATOMIC_ACQUIRE);
    BlockReason reason = target->wait.reason;
    spinlock_release(&target->state_lock);

    if ((blocked & (1U << SIGCHLD)) == 0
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
    uint32_t pending = __atomic_load_n(&thread->signals.pending, __ATOMIC_ACQUIRE)
        & ~__atomic_load_n(&thread->signals.blocked, __ATOMIC_ACQUIRE);
    pending &= ~1U; // Signal 0 is invalid.
    if (__builtin_expect(pending == 0U, 1)) return 0;

    const NevaThread* leader = thread->thread_group_leader
        ? thread->thread_group_leader : thread;
    while (pending != 0U) {
        int signal_number = __builtin_ctz(pending);
        pending &= pending - 1U;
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
                             uint32_t mask, int update, TrapFrame* frame) {
    NevaThread* leader = thread_process_leader(thread);
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    frame->x[0] = (uintptr_t)leader->signals.handlers[sig];
    frame->x[1] = leader->signals.handler_masks[sig];
    if (update) {
        __atomic_store_n(&leader->signals.handlers[sig], handler, __ATOMIC_RELEASE);
        leader->signals.handler_masks[sig] = mask & NEVA_SIGNAL_MASK_ALL;
        if (handler == SIG_IGN) {
            for (int i = 0; i < g_sched_thread_count; i++) {
                NevaThread* member = g_sched_threads[i];
                if (member && member->tgid == leader->id) {
                    __atomic_fetch_and(&member->signals.pending,
                                       ~(1U << sig), __ATOMIC_RELEASE);
                }
            }
        }
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
}

uint32_t scheduler_signal_mask(NevaThread* thread, int operation, uint32_t mask) {
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    spinlock_acquire(&thread->state_lock);
    uint32_t old = thread->signals.blocked;
    uint32_t next = old;
    mask &= NEVA_SIGNAL_MASK_ALL;
    if (operation == 0) next |= mask;
    if (operation == 1) next &= ~mask;
    if (operation == 2) next = mask;
    __atomic_store_n(&thread->signals.blocked, next, __ATOMIC_RELEASE);
    uint32_t stops = thread->signals.pending & ~next
        & ((1U << SIGTSTP) | (1U << SIGTTIN) | (1U << SIGTTOU));
    spinlock_release(&thread->state_lock);

    NevaThread* leader = thread_process_leader(thread);
    int changed = 0;
    for (int sig = SIGTSTP; sig <= SIGTTOU; sig++) {
        if ((stops & (1U << sig))
            && __atomic_load_n(&leader->signals.handlers[sig], __ATOMIC_ACQUIRE) == SIG_DFL) {
            if (sched_apply_job_signal_locked(thread, sig, 0, &changed) == NEVA_STATUS_OK) {
                __atomic_fetch_and(&thread->signals.pending,
                                   ~(1U << sig), __ATOMIC_RELEASE);
            }
            break;
        }
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    if (changed) {
        service_process_signal_state(thread);
        irq_controller_send_reschedule();
    }
    return old;
}

int scheduler_signal_suspend(NevaThread* thread, uint32_t mask, TrapFrame* frame) {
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

static int signal_stops_by_default(const NevaThread* thread,
                                   int signal_number) {
    if (signal_number == SIGSTOP) return 1;
    if (signal_number != SIGTSTP && signal_number != SIGTTIN
        && signal_number != SIGTTOU) return 0;
    if (__atomic_load_n(&thread->signals.blocked, __ATOMIC_ACQUIRE) & (1U << signal_number)) {
        return 0;
    }
    const NevaThread* leader = thread->thread_group_leader
        ? thread->thread_group_leader : thread;
    return __atomic_load_n(&leader->signals.handlers[signal_number], __ATOMIC_ACQUIRE) == SIG_DFL;
}

// Caller holds g_sched_lock (Level 1) and does NOT hold thread->state_lock.
NevaStatus sched_apply_job_signal_locked(NevaThread* thread,
                                         int signal_number,
                                         int capacity_checked,
                                         int* changed_out) {
    *changed_out = 0;
    if (!thread || __atomic_load_n(&thread->state, __ATOMIC_ACQUIRE) >= THREAD_DYING) {
        return NEVA_STATUS_STALE;
    }
    if (signal_number == SIGCONT) {
        spinlock_acquire(&thread->state_lock);
        __atomic_fetch_and(&thread->signals.pending,
                           ~((1U << SIGSTOP) | (1U << SIGTSTP)
                             | (1U << SIGTTIN) | (1U << SIGTTOU)),
                           __ATOMIC_RELEASE);
        int was_stopped = (thread->state == THREAD_STOPPED);
        if (was_stopped) {
            if (!capacity_checked && !sched_transition_report_capacity_locked(thread)) {
                spinlock_release(&thread->state_lock);
                return NEVA_STATUS_LIMIT_REACHED;
            }
            ThreadState restored = thread->stop_resume_state;
            if (restored == THREAD_RUNNING || restored == THREAD_STOPPED) {
                restored = THREAD_READY;
            }
            __atomic_store_n(&thread->state, restored, __ATOMIC_RELEASE);
            if (restored == THREAD_READY) {
                uint64_t now_ns = (thread->priority == THREAD_PRIORITY_LOW)
                    ? timekeeping_monotonic_ns() : 0ULL;
                sched_runq_enqueue_state_locked(thread, now_ns);
            }
        }
        sighandler_t handler = __atomic_load_n(
            &thread_process_leader(thread)->signals.handlers[SIGCONT], __ATOMIC_ACQUIRE);
        if (handler != SIG_DFL && handler != SIG_IGN) {
            __atomic_fetch_or(&thread->signals.pending, 1U << SIGCONT, __ATOMIC_RELEASE);
        }
        spinlock_release(&thread->state_lock);

        if (was_stopped) {
            uint64_t sequence = service_process_record_transition(
                thread, NEVA_PROCESS_RUNNING,
                NEVA_PROCESS_TRANSITION_CONTINUED);
            sched_enqueue_transition_report_locked(
                thread, WAIT_KIND_CONTINUED, SIGCONT, sequence);
            *changed_out = 1;
        }
        return NEVA_STATUS_OK;
    }

    if (signal_stops_by_default(thread, signal_number)) {
        if (signal_number != SIGSTOP
            && __atomic_load_n(&thread->service_group_orphaned, __ATOMIC_ACQUIRE)) {
            __atomic_fetch_and(&thread->signals.pending,
                               ~(1U << signal_number), __ATOMIC_RELEASE);
            return NEVA_STATUS_OK;
        }
        spinlock_acquire(&thread->state_lock);
        __atomic_fetch_and(&thread->signals.pending, ~(1U << SIGCONT), __ATOMIC_RELEASE);
        if (thread->state == THREAD_STOPPED) {
            spinlock_release(&thread->state_lock);
            return NEVA_STATUS_OK;
        }
        if (!capacity_checked && !sched_transition_report_capacity_locked(thread)) {
            spinlock_release(&thread->state_lock);
            return NEVA_STATUS_LIMIT_REACHED;
        }
        __atomic_fetch_and(&thread->signals.pending,
                           ~(1U << signal_number), __ATOMIC_RELEASE);
        thread->stop_resume_state = thread->state == THREAD_RUNNING
            ? THREAD_READY : thread->state;
        sched_runq_remove_state_locked(thread);
        __atomic_store_n(&thread->state, THREAD_STOPPED, __ATOMIC_RELEASE);
        spinlock_release(&thread->state_lock);

        uint64_t sequence = service_process_record_transition(
            thread, NEVA_PROCESS_STOPPED,
            NEVA_PROCESS_TRANSITION_STOPPED);
        sched_enqueue_transition_report_locked(
            thread, WAIT_KIND_STOPPED, signal_number, sequence);
        *changed_out = 1;
        return NEVA_STATUS_OK;
    }

    if (__atomic_load_n(&thread_process_leader(thread)->signals.handlers[signal_number],
                        __ATOMIC_ACQUIRE) == SIG_IGN) {
        return NEVA_STATUS_OK;
    }
    spinlock_acquire(&thread->state_lock);
    __atomic_fetch_or(&thread->signals.pending, 1U << signal_number, __ATOMIC_RELEASE);
    spinlock_release(&thread->state_lock);
    return NEVA_STATUS_OK;
}

static int scheduler_signal_thread_mode(NevaThread* thread, int signal_number,
                                        int mandatory) {
    if (!thread || thread->address_space == NULL
        || signal_number <= 0 || signal_number >= NSIG) {
        return -1;
    }
    if (signal_number == SIGKILL) {
        return scheduler_request_signal_kill(thread->id, signal_number);
    }

    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    if (__atomic_load_n(&thread->state, __ATOMIC_ACQUIRE) >= THREAD_DYING) {
        spinlock_release(&g_sched_lock);
        spinlock_irq_restore(flags);
        return -1;
    }
    int changed = 0;
    NevaStatus status = sched_apply_job_signal_locked(
        thread, signal_number, mandatory, &changed);
    PagerRequestWaiter* pager_waiter = NULL;
    int woke_idle = -1;
    int ordinary = !signal_stops_by_default(thread, signal_number);
    int deliverable = sched_deliverable_signal_locked(thread);

    if (status == NEVA_STATUS_OK && ordinary && deliverable) {
        spinlock_acquire(&thread->state_lock);
        ThreadState st = thread->state;
        BlockReason reason = thread->wait.reason;
        spinlock_release(&thread->state_lock);

        if (st == THREAD_BLOCKED
            || (st == THREAD_STOPPED && reason != BLOCK_REASON_NONE)) {
            if (reason == BLOCK_REASON_EVENT
                || reason == BLOCK_REASON_EVENT_ANY
                || reason == BLOCK_REASON_FUTEX
                || reason == BLOCK_REASON_SIGNAL
                || reason == BLOCK_REASON_CHILD) {
                if (reason == BLOCK_REASON_EVENT
                    || reason == BLOCK_REASON_EVENT_ANY) {
                    audit_metric_add(AUDIT_METRIC_EVENT_WAKE_INTERRUPTED, 1);
                }
                pager_waiter = sched_wait_cancel_sched_locked(
                    thread, NEVA_STATUS_INTERRUPTED, 1);
                if (__atomic_load_n(&thread->state, __ATOMIC_ACQUIRE) == THREAD_READY) {
                    woke_idle = sched_pick_idle_cpu_for_thread(thread);
                }
            } else if (__atomic_load_n(&thread_process_leader(thread)->signals.handlers[deliverable],
                                       __ATOMIC_ACQUIRE) == SIG_DFL
                       || (reason != BLOCK_REASON_IPC_CALL
                           && reason != BLOCK_REASON_IPC_RECEIVE
                           && reason != BLOCK_REASON_IPC_ASYNC)) {
                pager_waiter = sched_wait_cancel_sched_locked(thread, NEVA_STATUS_OK, 1);
                if (__atomic_load_n(&thread->state, __ATOMIC_ACQUIRE) == THREAD_READY) {
                    woke_idle = sched_pick_idle_cpu_for_thread(thread);
                }
            }
        }
    }
    if (status == NEVA_STATUS_OK && changed && woke_idle < 0
        && __atomic_load_n(&thread->state, __ATOMIC_ACQUIRE) == THREAD_READY) {
        woke_idle = sched_pick_idle_cpu_for_thread(thread);
    }

    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    sched_finish_pager_wait_cancel(pager_waiter);
    if (changed) service_process_signal_state(thread);
    if (status == NEVA_STATUS_OK) {
        if (changed) irq_controller_send_reschedule();
        sched_wake_idle_cpu_if_needed(woke_idle);
        return 0;
    }
    return (int)status;
}

int scheduler_signal_thread(NevaThread* thread, int signal_number) {
    return scheduler_signal_thread_mode(thread, signal_number, 0);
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
            if (scheduler_request_signal_kill(members[i]->id, SIGKILL) < 0) {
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
            if (!members[i] || members[i]->id != unmasked_member_pid) continue;
            status = __atomic_load_n(&members[i]->state, __ATOMIC_ACQUIRE) >= THREAD_DYING
                ? NEVA_STATUS_STALE
                : signal_generation_suppressed(&members[i]->signals, signal_number)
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
        if (!thread || thread->address_space == NULL
            || __atomic_load_n(&thread->state, __ATOMIC_ACQUIRE) >= THREAD_DYING) {
            status = (thread && thread->address_space == NULL)
                ? NEVA_STATUS_ACCESS_DENIED : NEVA_STATUS_STALE;
            break;
        }
        ThreadState st = __atomic_load_n(&thread->state, __ATOMIC_ACQUIRE);
        int transitions = signal_number == SIGCONT
            ? st == THREAD_STOPPED
            : signal_stops_by_default(thread, signal_number)
                  && st != THREAD_STOPPED
                  && (signal_number == SIGSTOP
                      || !__atomic_load_n(&thread->service_group_orphaned, __ATOMIC_ACQUIRE));
        if (transitions && !sched_transition_report_capacity_locked(thread)) {
            status = NEVA_STATUS_LIMIT_REACHED;
            break;
        }
    }

    uint64_t changed_bits[(SCHED_MAX_THREADS + 63U) / 64U] = { 0 };
    uint32_t woken_count = 0U;
    if (status == NEVA_STATUS_OK) {
        for (uint32_t i = 0; i < member_count; i++) {
            int member_changed = 0;
            status = sched_apply_job_signal_locked(
                members[i], signal_number, 1, &member_changed);
            if (status == NEVA_STATUS_OK && sched_deliverable_signal_locked(members[i])) {
                spinlock_acquire(&members[i]->state_lock);
                BlockReason reason = members[i]->wait.reason;
                spinlock_release(&members[i]->state_lock);
                if (reason == BLOCK_REASON_EVENT
                    || reason == BLOCK_REASON_EVENT_ANY
                    || reason == BLOCK_REASON_FUTEX
                    || reason == BLOCK_REASON_CHILD
                    || reason == BLOCK_REASON_SIGNAL) {
                    (void)sched_wait_cancel_sched_locked(
                        members[i], NEVA_STATUS_INTERRUPTED, 1);
                    if (__atomic_load_n(&members[i]->state, __ATOMIC_ACQUIRE) == THREAD_READY) {
                        woken_count++;
                    }
                }
            }
            if (member_changed) {
                changed_bits[i >> 6] |= (1ULL << (i & 63U));
                if (__atomic_load_n(&members[i]->state, __ATOMIC_ACQUIRE) == THREAD_READY) {
                    woken_count++;
                }
            }
            if (status != NEVA_STATUS_OK) break;
        }
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    if (status != NEVA_STATUS_OK) return status;

    int reschedule = 0;
    for (uint32_t i = 0; i < member_count; i++) {
        if ((changed_bits[i >> 6] & (1ULL << (i & 63U))) == 0) continue;
        service_process_signal_state(members[i]);
        reschedule = 1;
    }
    if (reschedule) irq_controller_send_reschedule();
    if (woken_count > 0U) {
        uint32_t wake_mask = sched_pick_idle_cpus(woken_count > 32U ? 32U : woken_count);
        sched_wake_idle_cpus_if_needed(wake_mask);
    }
    return NEVA_STATUS_OK;
}
