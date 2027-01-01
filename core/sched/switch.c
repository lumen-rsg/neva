#include "sched_internal.h"
#include "arch_cpu.h"
#include "cpulocal.h"
#include "debug.h"
#include "ipc_buffer.h"
#include "irq_controller.h"
#include "mmu.h"
#include "timekeeping.h"
#include "tls_context.h"

extern void scheduler_idle(void);
extern void sched_notify_ipc_peer_death_locked(uint32_t dead_pid);
[[noreturn]] extern void scheduler_enter_idle_stack(uint64_t sp);
[[noreturn]] extern void restore_context_and_eret(uint64_t sp);

static void sched_account_cpu(uint32_t cpu_id, NevaThread* prev,
                              int was_busy, uint64_t now) {
    if (cpu_id >= MAX_CPUS) return;
    CpuSchedStats* st = &g_cpu_sched_stats[cpu_id];
    uint64_t last = st->last_state_ns;
    if (last != 0ULL && now >= last) {
        uint64_t delta = now - last;
        if (prev) {
            __atomic_store_n(&st->busy_ns, st->busy_ns + delta, __ATOMIC_RELAXED);
            prev->cpu_time_ns += delta;
        } else if (was_busy) {
            __atomic_store_n(&st->busy_ns, st->busy_ns + delta, __ATOMIC_RELAXED);
        } else {
            __atomic_store_n(&st->idle_ns, st->idle_ns + delta, __ATOMIC_RELAXED);
        }
    }
    __atomic_store_n(&st->last_state_ns, now, __ATOMIC_RELAXED);
}

typedef struct {
    int wake_cpu;
    int need_reap;
} RetiredDrainResult;

static RetiredDrainResult sched_drain_stale_retired(CpuLocal* cl,
                                                    const NevaThread* active,
                                                    uint64_t now_ns) {
    RetiredDrainResult res = { -1, 0 };
    if (!cl || !cl->retired_thread) return res;
    NevaThread* old = cl->retired_thread;
    cl->retired_thread = NULL;
    if (old == active) return res;

    spinlock_acquire(&old->state_lock);
    __atomic_store_n(&old->on_cpu, 0U, __ATOMIC_RELEASE);
    ThreadState st = old->state;
    if (st == THREAD_READY) {
        sched_runq_enqueue_state_locked(old, now_ns);
        res.wake_cpu = sched_pick_idle_cpu_for_thread(old);
    } else if (st >= THREAD_ZOMBIE) {
        res.need_reap = 1;
    }
    spinlock_release(&old->state_lock);
    return res;
}

static void switch_ttbr0(AddressSpace* as) {
    mmu_activate_address_space(as);
}

// Called by the Trap Handler and IRQ Handler; masks IRQs before switching.
// Hot path takes ZERO global locks (no g_ipc_rendezvous_lock, no g_sched_lock):
// only per-thread state_lock and per-CPU rq->lock (NV-C02).
uint64_t scheduler_switch(uint64_t current_sp) {
    if (__atomic_load_n(&g_sched_thread_count, __ATOMIC_ACQUIRE) == 0) {
        return current_sp;
    }
    arch_irq_disable();
    CpuLocal* cl = cpulocal_get();
    if (cl) {
        cl->syscall_depth = 0U;
        cl->preempt_requested = 0;
    }

    uint64_t now_ns = timekeeping_monotonic_ns();
    NevaThread* previous = cl->current_thread;
    RetiredDrainResult drained = sched_drain_stale_retired(cl, previous, now_ns);
    int need_reap = drained.need_reap;
    int stale_wake_cpu = drained.wake_cpu;
    sched_account_cpu(cl->cpu_id, previous, previous != NULL, now_ns);

    PagerRequestWaiter* pager_waiter = NULL;
    int previous_still_runnable = 0;
    int previous_dying = 0;
    AddressSpace* prev_as = previous ? previous->address_space : NULL;

    if (previous) {
        spinlock_acquire(&previous->state_lock);
        previous->kernel_sp = current_sp;
        ThreadState st = previous->state;
        if (st == THREAD_RUNNING) {
            __atomic_store_n(&previous->state, THREAD_READY, __ATOMIC_RELEASE);
            __atomic_store_n(&previous->running_cpu, THREAD_CPU_NONE, __ATOMIC_RELEASE);
            previous_still_runnable = 1;
        } else if (st == THREAD_READY) {
            // Woken concurrently between setting THREAD_BLOCKED and entering
            // scheduler_switch() (e.g. kreaper or IPC wakeup while still on_cpu).
            sched_runq_remove_state_locked(previous);
            __atomic_store_n(&previous->running_cpu, THREAD_CPU_NONE, __ATOMIC_RELEASE);
            previous_still_runnable = 1;
        } else if (st == THREAD_DYING) {
            sched_runq_remove_state_locked(previous);
            previous_dying = 1;
        } else {
            sched_runq_remove_state_locked(previous);
            __atomic_store_n(&previous->running_cpu, THREAD_CPU_NONE, __ATOMIC_RELEASE);
        }
        spinlock_release(&previous->state_lock);

        if (previous_dying) {
            (void)ipc_rendezvous_lock();
            spinlock_acquire(&g_sched_lock);
            pager_waiter = sched_stop_thread_locked(previous, previous->exit_code);
            spinlock_release(&g_sched_lock);
            ipc_rendezvous_release();
            need_reap = 1;
        }
    }

    NevaThread* incoming = sched_dequeue_and_activate(
        cl->cpu_id, previous_still_runnable, now_ns, cl);

    if (!incoming && previous_still_runnable) {
        // No other runnable thread exists: keep previous on this CPU without
        // bouncing through the idle stack, saving/restoring FP, or switching TTBR0.
        spinlock_acquire(&previous->state_lock);
        ThreadState st = previous->state;
        if (st == THREAD_READY) {
            __atomic_store_n(&cl->current_thread, previous, __ATOMIC_RELEASE);
            __atomic_store_n(&previous->state, THREAD_RUNNING, __ATOMIC_RELEASE);
            __atomic_store_n(&previous->running_cpu, cl->cpu_id, __ATOMIC_RELEASE);
            previous->last_cpu = cl->cpu_id;
            __atomic_store_n(&previous->on_cpu, 1U, __ATOMIC_RELEASE);
            incoming = previous;
            spinlock_release(&previous->state_lock);
        } else if (st == THREAD_DYING) {
            spinlock_release(&previous->state_lock);
            previous_dying = 1;
            (void)ipc_rendezvous_lock();
            spinlock_acquire(&g_sched_lock);
            pager_waiter = sched_stop_thread_locked(previous, previous->exit_code);
            spinlock_release(&g_sched_lock);
            ipc_rendezvous_release();
            need_reap = 1;
        } else {
            spinlock_release(&previous->state_lock);
        }
    }

    if (!incoming) {
        if (previous) {
            cl->retired_thread = previous;
        }
        uint64_t idle_sp = cl->idle_sp;
        __atomic_store_n(&cl->current_thread, NULL, __ATOMIC_RELEASE);
        int save_prev_fp = previous && prev_as != NULL && !previous_dying;

        // Save outgoing user FP/TLS while IRQs stay masked and previous->on_cpu == 1.
        if (save_prev_fp) {
            fp_context_save(&previous->fp_state);
            tls_context_save(&previous->tls_base);
        }
        if (prev_as != NULL) {
            switch_ttbr0(NULL);
        }
        tls_context_restore(0);
        sched_wake_idle_cpu_if_needed(stale_wake_cpu);
        if (need_reap) sched_wake_kreaper();
        sched_finish_pager_wait_cancel(pager_waiter);
        scheduler_enter_idle_stack(idle_sp);
    }

    int switched = (incoming != previous);
    if (previous && switched) {
        // Protect every outgoing kernel stack until the trap epilogue installs
        // the selected thread's SP and crosses scheduler_complete_handoff().
        cl->retired_thread = previous;
    }
    if (cl->cpu_id < MAX_CPUS && switched) {
        uint64_t csw = g_cpu_sched_stats[cl->cpu_id].context_switches + 1ULL;
        __atomic_store_n(&g_cpu_sched_stats[cl->cpu_id].context_switches, csw,
                         __ATOMIC_RELAXED);
    }

    uint64_t next_sp = incoming->kernel_sp;
    AddressSpace* next_as = incoming->address_space;
    int save_prev_fp = previous && switched && prev_as != NULL && !previous_dying;
    int restore_next_fp = switched && next_as != NULL;

    // Perform FP/TLS save & restore, TTBR0 switch, and timer arming outside
    // all locks while IRQs remain masked. Kernel threads and same-thread
    // continuations skip FP/TLS completely (NV-H04).
    if (save_prev_fp) {
        fp_context_save(&previous->fp_state);
        tls_context_save(&previous->tls_base);
    }
    if (switched && next_as != prev_as) {
        switch_ttbr0(next_as);
    }
    sched_arm_running_timer(cl->cpu_id, now_ns, 1);
    if (restore_next_fp) {
        fp_context_restore(&incoming->fp_state);
        tls_context_restore(incoming->tls_base);
    }
    sched_wake_idle_cpu_if_needed(stale_wake_cpu);
    if (need_reap) sched_wake_kreaper();
    sched_finish_pager_wait_cancel(pager_waiter);
    return next_sp;
}

[[noreturn]] static void scheduler_exit_common(int exit_code, int whole_group,
                                               NevaThread* exec_handoff_leader) {
    arch_irq_disable();
    CpuLocal* cl = cpulocal_get();
    if (cl) {
        cl->syscall_depth = 0U;
        cl->preempt_requested = 0;
    }

    uint64_t now_ns = timekeeping_monotonic_ns();
    NevaThread* dead = cl->current_thread;
    AddressSpace* dead_as = dead ? dead->address_space : NULL;
    RetiredDrainResult drained = sched_drain_stale_retired(cl, dead, now_ns);
    int need_reap = drained.need_reap;
    int stale_wake_cpu = drained.wake_cpu;
    int handoff_wake_cpu = -1;
    sched_account_cpu(cl->cpu_id, dead, dead != NULL, now_ns);

    PagerRequestWaiter* pager_waiters[SCHED_PAGER_WAITERS_MAX] = { 0 };
    uint32_t waiter_count = 0;

    if (dead) {
        (void)ipc_rendezvous_lock();
        spinlock_acquire(&g_sched_lock);
        if (exec_handoff_leader != NULL && exec_handoff_leader != dead) {
            dead->clear_tid_va = 0U;
            if (exec_handoff_leader->tg_exiting != 0U) {
                // Fatal group exit raced with multi-threaded exec handoff.
                // Abort leader revival and finish terminating the group with
                // the leader's recorded exit status/signal.
                exit_code = exec_handoff_leader->exit_code;
                if (exec_handoff_leader->exit_signal != 0U
                    && dead->exit_signal == 0U) {
                    dead->exit_signal = exec_handoff_leader->exit_signal;
                }
                exec_handoff_leader->tg_exec_reviving = 0U;
                exec_handoff_leader->tg_exec_in_progress = 0U;
                exec_handoff_leader = NULL;
                whole_group = 1;
            }
        } else {
            exec_handoff_leader = NULL;
        }

        dead->exit_code = exit_code;
        spinlock_acquire(&dead->state_lock);
        sched_runq_remove_state_locked(dead);
        spinlock_release(&dead->state_lock);

        if (exec_handoff_leader != NULL) {
            // Atomically retire the exec'ing sibling BEFORE making the leader
            // runnable with tg_live_threads == 1. That prevents the leader from
            // observing a stale live count of 2 or having its exit status
            // overwritten if it immediately calls SYS_THREAD_EXIT on another CPU.
            sched_notify_ipc_peer_death_locked(dead->id);
            PagerRequestWaiter* self_pw = sched_wait_cancel_sched_locked(
                dead, NEVA_STATUS_CANCELLED, 0);
            if (self_pw && waiter_count < SCHED_PAGER_WAITERS_MAX) {
                pager_waiters[waiter_count++] = self_pw;
            }
            dead->address_space = NULL;
            spinlock_acquire(&dead->state_lock);
            __atomic_store_n(&dead->running_cpu, THREAD_CPU_NONE, __ATOMIC_RELEASE);
            __atomic_store_n(&dead->state, THREAD_REAPABLE, __ATOMIC_RELEASE);
            spinlock_release(&dead->state_lock);
            dead->resources_released = 1;
            dead->reap_requested = 1;
            sched_reap_enqueue_locked(dead);
            need_reap = 1;

            sched_reap_remove_locked(exec_handoff_leader);
            exec_handoff_leader->tg_leader_exited_early = 0U;
            exec_handoff_leader->tg_exec_reviving = 0U;
            exec_handoff_leader->tg_exec_in_progress = 0U;
            exec_handoff_leader->tg_live_threads = 1U;
            exec_handoff_leader->resources_released = 0U;
            exec_handoff_leader->reap_requested = 0U;
            exec_handoff_leader->exit_code = 0;
            exec_handoff_leader->exit_signal = 0U;
            spinlock_acquire(&exec_handoff_leader->state_lock);
            sched_wait_reset_state_locked(exec_handoff_leader);
            __atomic_store_n(&exec_handoff_leader->running_cpu, THREAD_CPU_NONE,
                             __ATOMIC_RELEASE);
            __atomic_store_n(&exec_handoff_leader->state, THREAD_READY,
                             __ATOMIC_RELEASE);
            uint64_t enqueue_now_ns =
                (exec_handoff_leader->priority == THREAD_PRIORITY_LOW)
                ? now_ns : 0ULL;
            sched_runq_enqueue_state_locked(exec_handoff_leader, enqueue_now_ns);
            handoff_wake_cpu = sched_pick_idle_cpu_for_thread(exec_handoff_leader);
            spinlock_release(&exec_handoff_leader->state_lock);
        } else if (whole_group) {
            NevaThread* leader = thread_process_leader(dead);
            leader->tg_exiting = 1;
            leader->tg_exec_reviving = 0;
            if (dead->exit_signal != 0U) {
                leader->exit_signal = dead->exit_signal;
            }
            if (leader->tg_leader_exited_early) {
                leader->exit_code = exit_code;
            }
            for (int i = 0; i < g_sched_thread_count; i++) {
                NevaThread* member = g_sched_threads[i];
                if (!member || member == dead || member->tgid != leader->id) {
                    continue;
                }
                spinlock_acquire(&member->state_lock);
                if (member->state >= THREAD_DYING) {
                    spinlock_release(&member->state_lock);
                    continue;
                }
                member->exit_signal = dead->exit_signal;
                uint32_t owner_cpu = sched_thread_owner_cpu(member);
                if (member->state == THREAD_RUNNING && owner_cpu != THREAD_CPU_NONE) {
                    __atomic_store_n(&member->state, THREAD_DYING, __ATOMIC_RELEASE);
                    member->exit_code = exit_code;
                    __atomic_store_n(&member->running_cpu, owner_cpu, __ATOMIC_RELEASE);
                    spinlock_release(&member->state_lock);
                } else {
                    spinlock_release(&member->state_lock);
                    PagerRequestWaiter* pw = sched_stop_thread_locked(member, exit_code);
                    if (pw && waiter_count < SCHED_PAGER_WAITERS_MAX) {
                        pager_waiters[waiter_count++] = pw;
                    }
                }
            }
            if (dead->thread_group_leader != NULL) {
                spinlock_acquire(&leader->state_lock);
                if (leader->state < THREAD_DYING) {
                    leader->exit_signal = dead->exit_signal;
                    uint32_t owner_cpu = sched_thread_owner_cpu(leader);
                    if (leader->state == THREAD_RUNNING && owner_cpu != THREAD_CPU_NONE) {
                        __atomic_store_n(&leader->state, THREAD_DYING, __ATOMIC_RELEASE);
                        leader->exit_code = exit_code;
                        __atomic_store_n(&leader->running_cpu, owner_cpu, __ATOMIC_RELEASE);
                        spinlock_release(&leader->state_lock);
                    } else if (leader->state < THREAD_ZOMBIE) {
                        spinlock_release(&leader->state_lock);
                        PagerRequestWaiter* pw = sched_stop_thread_locked(leader, exit_code);
                        if (pw && waiter_count < SCHED_PAGER_WAITERS_MAX) {
                            pager_waiters[waiter_count++] = pw;
                        }
                    } else {
                        spinlock_release(&leader->state_lock);
                    }
                } else {
                    spinlock_release(&leader->state_lock);
                }
            }
            PagerRequestWaiter* self_pw = sched_stop_thread_locked(dead, exit_code);
            if (self_pw && waiter_count < SCHED_PAGER_WAITERS_MAX) {
                pager_waiters[waiter_count++] = self_pw;
            }
            need_reap = 1;
        } else if (dead->thread_group_leader == NULL && dead->tg_live_threads > 1U) {
            // Leader exiting early via SYS_THREAD_EXIT while siblings remain alive.
            // Cancel any legacy IPC peers and waits tied to the leader thread,
            // and publish tg_leader_exited_early before transitioning to ZOMBIE
            // so the process stays findable, signalable, killable, and waitable.
            sched_notify_ipc_peer_death_locked(dead->id);
            PagerRequestWaiter* self_pw = sched_wait_cancel_sched_locked(
                dead, NEVA_STATUS_CANCELLED, 0);
            if (self_pw && waiter_count < SCHED_PAGER_WAITERS_MAX) {
                pager_waiters[waiter_count++] = self_pw;
            }
            dead->tg_live_threads--;
            __atomic_store_n(&dead->tg_leader_exited_early, 1U, __ATOMIC_RELEASE);
            spinlock_acquire(&dead->state_lock);
            __atomic_store_n(&dead->state, THREAD_ZOMBIE, __ATOMIC_RELEASE);
            __atomic_store_n(&dead->running_cpu, THREAD_CPU_NONE, __ATOMIC_RELEASE);
            spinlock_release(&dead->state_lock);
        } else {
            PagerRequestWaiter* self_pw = sched_stop_thread_locked(dead, exit_code);
            if (self_pw && waiter_count < SCHED_PAGER_WAITERS_MAX) {
                pager_waiters[waiter_count++] = self_pw;
            }
            need_reap = 1;
        }
        // The reaper must not release this stack until the CPU has resumed on
        // a different thread or its durable idle stack.
        cl->retired_thread = dead;
        spinlock_release(&g_sched_lock);
        ipc_rendezvous_release();
    }

    NevaThread* incoming = sched_dequeue_and_activate(cl->cpu_id, 0, now_ns, cl);
    uint64_t target_sp = 0;
    uint64_t idle_sp = cl->idle_sp;
    AddressSpace* next_as = NULL;
    if (incoming) {
        if (cl->cpu_id < MAX_CPUS) {
            uint64_t csw = g_cpu_sched_stats[cl->cpu_id].context_switches + 1ULL;
            __atomic_store_n(&g_cpu_sched_stats[cl->cpu_id].context_switches, csw,
                             __ATOMIC_RELAXED);
        }
        target_sp = incoming->kernel_sp;
        next_as = incoming->address_space;
    } else {
        __atomic_store_n(&cl->current_thread, NULL, __ATOMIC_RELEASE);
    }

    if (incoming) {
        if (next_as != dead_as) {
            switch_ttbr0(next_as);
        }
        sched_arm_running_timer(cl->cpu_id, now_ns, 0);
        if (next_as != NULL) {
            fp_context_restore(&incoming->fp_state);
            tls_context_restore(incoming->tls_base);
        }
    } else {
        if (dead_as != NULL) {
            switch_ttbr0(NULL);
        }
        tls_context_restore(0);
    }

    sched_wake_idle_cpu_if_needed(stale_wake_cpu);
    if (handoff_wake_cpu >= 0 && incoming != exec_handoff_leader
        && handoff_wake_cpu != stale_wake_cpu) {
        sched_wake_idle_cpu_if_needed(handoff_wake_cpu);
    }
    if (need_reap) sched_wake_kreaper();
    for (uint32_t i = 0; i < waiter_count; i++) {
        sched_finish_pager_wait_cancel(pager_waiters[i]);
    }
    if (whole_group) irq_controller_send_reschedule();

    if (target_sp != 0) {
        restore_context_and_eret(target_sp);
    }
    scheduler_enter_idle_stack(idle_sp);
}

[[noreturn]] void scheduler_kill_current(int exit_code) {
    scheduler_exit_common(exit_code, 1, NULL);
}

[[noreturn]] void scheduler_exit_current_thread(int exit_code) {
    scheduler_exit_common(exit_code, 0, NULL);
}

[[noreturn]] void scheduler_exec_handoff_to_leader(NevaThread* current,
                                                   NevaThread* leader) {
    (void)current;
    scheduler_exit_common(0, 0, leader);
}

void scheduler_start(void) {
    spinlock_init(&g_sched_lock);
    spinlock_init(&g_event_lock);
    __atomic_store_n(&g_scheduler_active, 1, __ATOMIC_RELEASE);
    arch_cpu_send_event();

    arch_irq_disable();
    if (__atomic_load_n(&g_sched_thread_count, __ATOMIC_ACQUIRE) > 0) {
        CpuLocal* cl = cpulocal_get();
        uint64_t now_ns = timekeeping_monotonic_ns();
        NevaThread* first = sched_dequeue_and_activate(cl->cpu_id, 0, now_ns, cl);
        if (!first) {
            arch_irq_enable();
            LOG_ERROR0("PANIC: No alive threads to start.\n");
            while (1) arch_cpu_wait_event();
        }

        // Save the idle stack pointer so scheduler_switch() can return here
        // when all threads are blocked/dead (mirrors scheduler_idle()).
        cl->idle_sp = arch_read_stack_pointer();
        if (cl->cpu_id < MAX_CPUS) {
            __atomic_store_n(&g_cpu_sched_stats[cl->cpu_id].last_state_ns, now_ns,
                             __ATOMIC_RELAXED);
        }

        switch_ttbr0(first->address_space);
        sched_arm_running_timer(cl->cpu_id, now_ns, 0);
        uint64_t target_sp = first->kernel_sp;

        if (first->address_space != NULL) {
            fp_context_restore(&first->fp_state);
            tls_context_restore(first->tls_base);
        }
        // Keep DAIF.I set until eret restores the first thread's PSTATE.
        restore_context_and_eret(target_sp);
    }
    arch_irq_enable();
    while (1) arch_cpu_wait_event();
}

// Idle loop entry point for secondary CPUs (and idle re-entry from scheduler_switch).
__attribute__((used)) void scheduler_idle(void) {
    CpuLocal* cl = cpulocal_get();

    while (!__atomic_load_n(&g_scheduler_active, __ATOMIC_ACQUIRE)) {
        arch_cpu_wait_event();
    }

    // Keep one stable resume point per CPU across idle re-entries.
    if (cl->idle_sp == 0) {
        cl->idle_sp = arch_read_stack_pointer();
    }

    while (1) {
        arch_irq_disable();
        uint64_t now_ns = timekeeping_monotonic_ns();

        // Drain any thread retired on entry to the idle stack (zero g_sched_lock).
        RetiredDrainResult drained = sched_drain_stale_retired(cl, NULL, now_ns);
        if (drained.wake_cpu >= 0) sched_wake_idle_cpu_if_needed(drained.wake_cpu);
        if (drained.need_reap) sched_wake_kreaper();

        sched_cpu_mark_busy(cl->cpu_id);
        if (cl->cpu_id < MAX_CPUS && g_cpu_sched_stats[cl->cpu_id].last_state_ns == 0ULL) {
            __atomic_store_n(&g_cpu_sched_stats[cl->cpu_id].last_state_ns, now_ns,
                             __ATOMIC_RELAXED);
        }

        NevaThread* incoming = sched_dequeue_and_activate(cl->cpu_id, 0, now_ns, cl);
        if (!incoming) {
            // Publish idle bit with SEQ_CST, then perform Dekker re-check of
            // runqueues so a concurrent enqueue + sched_pick_idle_cpu cannot be
            // missed by both CPUs.
            sched_cpu_mark_idle(cl->cpu_id);
            if (sched_any_runq_nonempty()) {
                incoming = sched_dequeue_and_activate(cl->cpu_id, 0, now_ns, cl);
                if (incoming) {
                    sched_cpu_mark_busy(cl->cpu_id);
                }
            }
        }

        if (incoming) {
            sched_account_cpu(cl->cpu_id, NULL, 0, now_ns);
            if (cl->cpu_id < MAX_CPUS) {
                uint64_t csw = g_cpu_sched_stats[cl->cpu_id].context_switches + 1ULL;
                __atomic_store_n(&g_cpu_sched_stats[cl->cpu_id].context_switches, csw,
                                 __ATOMIC_RELAXED);
            }
            if (incoming->address_space != NULL) {
                switch_ttbr0(incoming->address_space);
            }
            sched_arm_running_timer(cl->cpu_id, now_ns, 0);
            uint64_t target_sp = incoming->kernel_sp;
            if (incoming->address_space != NULL) {
                fp_context_restore(&incoming->fp_state);
                tls_context_restore(incoming->tls_base);
            }
            // Keep IRQs masked until eret restores the thread's PSTATE.
            restore_context_and_eret(target_sp);
        }

        sched_arm_idle_timer(cl->cpu_id);
        // Execute WFI with IRQs masked so any interrupt arriving after the
        // runqueue check still wakes WFI instead of causing a lost wakeup.
        arch_cpu_wait_interrupt();
        arch_irq_enable();
    }
}
