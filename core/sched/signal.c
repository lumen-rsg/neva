#include "sched_internal.h"
#include "arch_cpu.h"
#include "audit_metrics.h"
#include "irq_controller.h"
#include "service_runtime.h"
#include "signal_runtime.h"

void sched_notify_sigchld_locked(NevaThread* child) {
    NevaThread* leader = NULL;
    for (int index = 0; index < g_sched_thread_count; index++) {
        NevaThread* t = g_sched_threads[index];
        if (t && t->id == child->parent_pid) {
            leader = t;
            break;
        }
    }
    if (!leader) return;
    if (leader->signals.handlers[SIGCHLD] == SIG_IGN) return;

    NevaThread* target = (leader->state < THREAD_DYING) ? leader : NULL;
    if (!target && leader->tg_leader_exited_early && leader->tg_live_threads > 0U) {
        for (int index = 0; index < g_sched_thread_count; index++) {
            NevaThread* member = g_sched_threads[index];
            if (member && member->tgid == leader->id
                && member->state < THREAD_DYING) {
                target = member;
                break;
            }
        }
    }
    if (!target) return;

    target->signals.pending |= 1U << SIGCHLD;
    if ((target->signals.blocked & (1U << SIGCHLD)) == 0
        && !target->signals.in_signal
        && leader->signals.handlers[SIGCHLD] != SIG_DFL
        && (target->wait.reason == BLOCK_REASON_SIGNAL
            || target->wait.reason == BLOCK_REASON_EVENT
            || target->wait.reason == BLOCK_REASON_EVENT_ANY)) {
        (void)sched_wait_cancel_locked(target, NEVA_STATUS_INTERRUPTED, 1);
    }
}

int sched_deliverable_signal_locked(const NevaThread* thread) {
    if (!thread || thread->signals.in_signal) return 0;
    const NevaThread* leader = thread->thread_group_leader
        ? thread->thread_group_leader : thread;
    uint32_t pending = thread->signals.pending & ~thread->signals.blocked;
    for (int signal_number = 1; signal_number < NSIG; signal_number++) {
        if ((pending & (1U << signal_number)) != 0
            && leader->signals.handlers[signal_number] != SIG_IGN) {
            if (leader->signals.handlers[signal_number] == SIG_DFL
                && (signal_number == SIGCHLD || signal_number == SIGCONT
                    || signal_number == SIGWINCH)) continue;
            return signal_number;
        }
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
        leader->signals.handlers[sig] = handler;
        leader->signals.handler_masks[sig] = mask & NEVA_SIGNAL_MASK_ALL;
        if (handler == SIG_IGN) {
            for (int i = 0; i < g_sched_thread_count; i++) {
                NevaThread* member = g_sched_threads[i];
                if (member && member->tgid == leader->id) {
                    member->signals.pending &= ~(1U << sig);
                }
            }
        }
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
}

uint32_t scheduler_signal_mask(NevaThread* thread, int operation, uint32_t mask) {
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    uint32_t old = thread->signals.blocked;
    mask &= NEVA_SIGNAL_MASK_ALL;
    if (operation == 0) thread->signals.blocked |= mask;
    if (operation == 1) thread->signals.blocked &= ~mask;
    if (operation == 2) thread->signals.blocked = mask;
    NevaThread* leader = thread_process_leader(thread);
    int changed = 0;
    uint32_t stops = thread->signals.pending & ~thread->signals.blocked
        & ((1U << SIGTSTP) | (1U << SIGTTIN) | (1U << SIGTTOU));
    for (int sig = SIGTSTP; sig <= SIGTTOU; sig++) {
        if ((stops & (1U << sig)) && leader->signals.handlers[sig] == SIG_DFL) {
            if (sched_apply_job_signal_locked(thread, sig, 0, &changed) == NEVA_STATUS_OK) {
                thread->signals.pending &= ~(1U << sig);
            }
            break;
        }
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    if (changed) { service_process_signal_state(thread); irq_controller_send_reschedule(); }
    return old;
}

int scheduler_signal_suspend(NevaThread* thread, uint32_t mask, TrapFrame* frame) {
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_INTERRUPTED;
    if (thread->signals.in_signal || thread->wait.reason != BLOCK_REASON_NONE) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_STATE;
        spinlock_release(&g_sched_lock);
        spinlock_irq_restore(flags);
        return 0;
    }
    if (!thread->signals.suspended_mask) thread->signals.suspend_mask = thread->signals.blocked;
    thread->signals.suspended_mask = 1;
    thread->signals.blocked = mask & NEVA_SIGNAL_MASK_ALL;
    int blocked = !sched_deliverable_signal_locked(thread);
    if (blocked) {
        thread->wait.reason = BLOCK_REASON_SIGNAL;
        thread->wait.deadline_ns = NEVA_DEADLINE_INFINITE;
        sched_mark_blocked_locked(thread);
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    return blocked;
}

static int signal_stops_by_default(const NevaThread* thread,
                                   int signal_number) {
    if (signal_number == SIGSTOP) return 1;
    if (signal_number != SIGTSTP && signal_number != SIGTTIN
        && signal_number != SIGTTOU) return 0;
    if (thread->signals.blocked & (1U << signal_number)) return 0;
    const NevaThread* leader = thread->thread_group_leader
        ? thread->thread_group_leader : thread;
    return leader->signals.handlers[signal_number] == SIG_DFL;
}

NevaStatus sched_apply_job_signal_locked(NevaThread* thread,
                                         int signal_number,
                                         int capacity_checked,
                                         int* changed_out) {
    *changed_out = 0;
    if (!thread || thread->state >= THREAD_DYING) return NEVA_STATUS_STALE;
    if (signal_number == SIGCONT) {
        thread->signals.pending &= ~((1U << SIGSTOP) | (1U << SIGTSTP)
            | (1U << SIGTTIN) | (1U << SIGTTOU));
        if (thread->state == THREAD_STOPPED) {
            if (!capacity_checked && !sched_transition_report_capacity_locked(thread)) {
                return NEVA_STATUS_LIMIT_REACHED;
            }
            ThreadState restored = thread->stop_resume_state;
            if (restored == THREAD_RUNNING || restored == THREAD_STOPPED) {
                restored = THREAD_READY;
            }
            thread->state = restored;
            if (restored == THREAD_READY) {
                sched_runq_enqueue_locked(thread);
            }
            uint64_t sequence = service_process_record_transition(
                thread, NEVA_PROCESS_RUNNING,
                NEVA_PROCESS_TRANSITION_CONTINUED);
            sched_enqueue_transition_report_locked(
                thread, WAIT_KIND_CONTINUED, SIGCONT, sequence);
            *changed_out = 1;
        }
        sighandler_t handler = thread_process_leader(thread)->signals.handlers[SIGCONT];
        if (handler != SIG_DFL && handler != SIG_IGN) {
            thread->signals.pending |= 1U << SIGCONT;
        }
        return NEVA_STATUS_OK;
    }
    if (signal_stops_by_default(thread, signal_number)) {
        if (signal_number != SIGSTOP
            && __atomic_load_n(&thread->service_group_orphaned, __ATOMIC_ACQUIRE)) {
            thread->signals.pending &= ~(1U << signal_number);
            return NEVA_STATUS_OK;
        }
        thread->signals.pending &= ~(1U << SIGCONT);
        if (thread->state == THREAD_STOPPED) return NEVA_STATUS_OK;
        if (!capacity_checked && !sched_transition_report_capacity_locked(thread)) {
            return NEVA_STATUS_LIMIT_REACHED;
        }
        thread->signals.pending &= ~(1U << signal_number);
        thread->stop_resume_state = thread->state == THREAD_RUNNING
            ? THREAD_READY : thread->state;
        sched_runq_remove_locked(thread);
        thread->state = THREAD_STOPPED;
        uint64_t sequence = service_process_record_transition(
            thread, NEVA_PROCESS_STOPPED,
            NEVA_PROCESS_TRANSITION_STOPPED);
        sched_enqueue_transition_report_locked(
            thread, WAIT_KIND_STOPPED, signal_number, sequence);
        *changed_out = 1;
        return NEVA_STATUS_OK;
    }
    if (thread_process_leader(thread)->signals.handlers[signal_number] == SIG_IGN) {
        return NEVA_STATUS_OK;
    }
    thread->signals.pending |= 1U << signal_number;
    return NEVA_STATUS_OK;
}

static int scheduler_signal_thread_mode(NevaThread* thread, int signal_number, int mandatory) {
    if (!thread || signal_number <= 0 || signal_number >= NSIG) return -1;
    if (signal_number == SIGKILL) return scheduler_request_signal_kill(thread->id, signal_number);
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    if (thread->state >= THREAD_DYING) {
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
    if (status == NEVA_STATUS_OK && ordinary && deliverable
        && (thread->state == THREAD_BLOCKED
            || (thread->state == THREAD_STOPPED
                && thread->wait.reason != BLOCK_REASON_NONE))) {
        if (thread->wait.reason == BLOCK_REASON_EVENT
            || thread->wait.reason == BLOCK_REASON_EVENT_ANY
            || thread->wait.reason == BLOCK_REASON_FUTEX
            || thread->wait.reason == BLOCK_REASON_SIGNAL
            || thread->wait.reason == BLOCK_REASON_CHILD) {
            if (thread->wait.reason == BLOCK_REASON_EVENT
                || thread->wait.reason == BLOCK_REASON_EVENT_ANY) {
                audit_metric_add(AUDIT_METRIC_EVENT_WAKE_INTERRUPTED, 1);
            }
            pager_waiter = sched_wait_cancel_locked(
                thread, NEVA_STATUS_INTERRUPTED, 1);
            woke_idle = sched_pick_idle_cpu_locked();
        } else if (thread_process_leader(thread)->signals.handlers[deliverable] == SIG_DFL
                   || (thread->wait.reason != BLOCK_REASON_IPC_CALL
                   && thread->wait.reason != BLOCK_REASON_IPC_RECEIVE
                   && thread->wait.reason != BLOCK_REASON_IPC_ASYNC)) {
            // IPC owns its reply frame and borrowed resources until completion.
            // Waking here would return syscall input registers and permit a
            // later reply to overwrite an unrelated handler/syscall frame.
            // Keep the signal pending; reply/timeout/peer teardown releases it.
            // Default-fatal delivery cannot return to EL0 and retains its
            // existing wake/termination path, including IPC resource teardown.
            pager_waiter = sched_wait_cancel_locked(thread, NEVA_STATUS_OK, 1);
            woke_idle = sched_pick_idle_cpu_locked();
        }
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    sched_finish_pager_wait_cancel(pager_waiter);
    if (changed) service_process_signal_state(thread);
    if (status == NEVA_STATUS_OK) {
        if (changed) irq_controller_send_reschedule();
        arch_cpu_send_event();
        sched_wake_idle_cpu_if_needed(woke_idle);
        return 0;
    }
    return (int)status;
}

int scheduler_signal_thread(NevaThread* thread, int signal_number) {
    return scheduler_signal_thread_mode(thread, signal_number, 0);
}

void scheduler_signal_orphaned(NevaThread* thread) {
    // Orphan continuation is a lifecycle obligation, not a fallible request.
    // A stopped thread has at most MAX queued reports: the stop that produced
    // its state passed normal admission. The extra slot cannot be used by
    // ordinary signals, and a second continuation cannot transition it again.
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
            status = members[i]->state >= THREAD_DYING ? NEVA_STATUS_STALE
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
        if (!thread || thread->state >= THREAD_DYING) {
            status = NEVA_STATUS_STALE;
            break;
        }
        int transitions = signal_number == SIGCONT
            ? thread->state == THREAD_STOPPED
            : signal_stops_by_default(thread, signal_number)
                  && thread->state != THREAD_STOPPED
                  && (signal_number == SIGSTOP
                      || !__atomic_load_n(&thread->service_group_orphaned, __ATOMIC_ACQUIRE));
        if (transitions && !sched_transition_report_capacity_locked(thread)) {
            status = NEVA_STATUS_LIMIT_REACHED;
            break;
        }
    }
    uint64_t changed_bits[(SCHED_MAX_THREADS + 63U) / 64U] = { 0 };
    if (status == NEVA_STATUS_OK) {
        for (uint32_t i = 0; i < member_count; i++) {
            int member_changed = 0;
            status = sched_apply_job_signal_locked(
                members[i], signal_number, 1, &member_changed);
            if (status == NEVA_STATUS_OK && sched_deliverable_signal_locked(members[i])
                && (members[i]->wait.reason == BLOCK_REASON_EVENT
                    || members[i]->wait.reason == BLOCK_REASON_EVENT_ANY
                    || members[i]->wait.reason == BLOCK_REASON_FUTEX
                    || members[i]->wait.reason == BLOCK_REASON_CHILD
                    || members[i]->wait.reason == BLOCK_REASON_SIGNAL)) {
                (void)sched_wait_cancel_locked(members[i], NEVA_STATUS_INTERRUPTED, 1);
            }
            if (member_changed) changed_bits[i >> 6] |= (1ULL << (i & 63U));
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
    arch_cpu_send_event();
    return NEVA_STATUS_OK;
}
