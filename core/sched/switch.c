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
[[noreturn]] extern void scheduler_enter_idle_stack(uint64_t sp);
[[noreturn]] extern void restore_context_and_eret(uint64_t sp);

static void sched_account_cpu_locked(uint32_t cpu_id, NevaThread* prev,
                                     int was_busy) {
    if (cpu_id >= MAX_CPUS) return;
    uint64_t now = timekeeping_monotonic_ns();
    CpuSchedStats* st = &g_cpu_sched_stats[cpu_id];
    if (st->last_state_ns != 0 && now >= st->last_state_ns) {
        uint64_t delta = now - st->last_state_ns;
        if (prev) {
            st->busy_ns += delta;
            prev->cpu_time_ns += delta;
        } else if (was_busy) {
            st->busy_ns += delta;
        } else {
            st->idle_ns += delta;
        }
    }
    st->last_state_ns = now;
}

static int sched_drain_stale_retired_locked(CpuLocal* cl,
                                            const NevaThread* active) {
    if (!cl || !cl->retired_thread) return -1;
    NevaThread* old = cl->retired_thread;
    cl->retired_thread = NULL;
    if (old == active) return -1;
    __atomic_store_n(&old->on_cpu, 0U, __ATOMIC_RELEASE);
    if (old->state == THREAD_READY) {
        sched_runq_enqueue_locked(old);
        return sched_pick_idle_cpu_for_thread_locked(old);
    }
    return -1;
}

static void switch_ttbr0(AddressSpace* as) {
    mmu_activate_address_space(as);
}

// This is called by the Trap Handler and IRQ Handler!
uint64_t scheduler_switch(uint64_t current_sp) {
    sched_reap_deferred();
    CpuLocal* cl = cpulocal_get();
    NevaThread* outgoing = cl ? cl->current_thread : NULL;
    // Save outgoing FP/SIMD and TLS state outside g_sched_lock while this CPU
    // still exclusively owns outgoing (cl->current_thread prevents migration).
    if (outgoing) {
        fp_context_save(&outgoing->fp_state);
        tls_context_save(&outgoing->tls_base);
    }

    uint64_t ipc_flags = ipc_rendezvous_lock();
    (void)spinlock_acquire_irqsave(&g_sched_lock);
    if (cl) {
        cl->syscall_depth = 0U;
        cl->preempt_requested = 0;
    }

    if (g_sched_thread_count == 0) {
        spinlock_release(&g_sched_lock);
        ipc_rendezvous_unlock(ipc_flags);
        return current_sp;
    }

    NevaThread* previous = cl->current_thread;
    int stale_wake_cpu = sched_drain_stale_retired_locked(cl, previous);
    sched_account_cpu_locked(cl->cpu_id, previous, previous != NULL);
    PagerRequestWaiter* pager_waiter = NULL;
    int previous_still_runnable = 0;
    // Save the current stack pointer into the suspended thread.
    if (previous) {
        previous->kernel_sp = current_sp;
        // Only demote to READY if still RUNNING (not killed/blocked during this quantum)
        if (previous->state == THREAD_RUNNING) {
            previous->state = THREAD_READY;
            previous->running_cpu = THREAD_CPU_NONE;
            previous_still_runnable = 1;
        } else if (previous->state == THREAD_STOPPED) {
            sched_runq_remove_locked(previous);
            previous->running_cpu = THREAD_CPU_NONE;
        } else if (previous->state == THREAD_DYING) {
            sched_runq_remove_locked(previous);
            pager_waiter = sched_stop_thread_locked(previous, previous->exit_code);
        } else {
            sched_runq_remove_locked(previous);
            previous->running_cpu = THREAD_CPU_NONE;
        }
    }

    NevaThread* incoming = sched_dequeue_next_locked(cl->cpu_id);
    if (!incoming && previous_still_runnable) {
        // No other runnable thread exists on any CPU: keep previous on this
        // CPU without bouncing through the idle stack.
        incoming = previous;
    }

    if (!incoming) {
        if (previous) {
            cl->retired_thread = previous;
        }
        uint64_t idle_sp = cl->idle_sp;
        cl->current_thread = NULL;
        switch_ttbr0(NULL);
        spinlock_release(&g_sched_lock);
        ipc_rendezvous_release();
        sched_wake_idle_cpu_if_needed(stale_wake_cpu);
        tls_context_restore(0);
        sched_finish_pager_wait_cancel(pager_waiter);
        // Keep IRQs masked until scheduler_enter_idle_stack installs the
        // durable per-CPU idle stack.
        scheduler_enter_idle_stack(idle_sp);
    }

    if (previous && incoming != previous) {
        // Protect every outgoing kernel stack, not only dead ones. The old CPU
        // remains on this stack until the assembly trap epilogue installs the
        // selected thread's SP and crosses scheduler_complete_handoff().
        cl->retired_thread = previous;
    }

    cl->current_thread = incoming;
    incoming->state = THREAD_RUNNING;
    incoming->running_cpu = cl->cpu_id;
    incoming->last_cpu = cl->cpu_id;
    __atomic_store_n(&incoming->on_cpu, 1U, __ATOMIC_RELEASE);
    if (cl->cpu_id < MAX_CPUS && incoming != previous) {
        g_cpu_sched_stats[cl->cpu_id].context_switches++;
    }

    // Switch TTBR0 if the new thread has its own address space
    if (incoming != previous) {
        switch_ttbr0(incoming->address_space);
    }
    sched_arm_running_timer_locked(cl->cpu_id);
    uint64_t next_sp = incoming->kernel_sp;

    spinlock_release(&g_sched_lock);
    ipc_rendezvous_release();
    sched_wake_idle_cpu_if_needed(stale_wake_cpu);

    // Restore incoming FP/SIMD and TLS outside global locks while IRQs stay masked.
    if (incoming != previous) {
        fp_context_restore(&incoming->fp_state);
        tls_context_restore(incoming->tls_base);
    }
    sched_finish_pager_wait_cancel(pager_waiter);
    // Keep IRQs masked until the assembly epilogue installs the selected
    // kernel stack and eret restores that thread's saved PSTATE.

    // Return the new stack pointer
    return next_sp;
}

[[noreturn]] static void scheduler_exit_common(int exit_code, int whole_group) {
    (void)ipc_rendezvous_lock();
    (void)spinlock_acquire_irqsave(&g_sched_lock);
    CpuLocal* cl = cpulocal_get();
    if (cl) {
        cl->syscall_depth = 0U;
        cl->preempt_requested = 0;
    }
    NevaThread* dead = cl->current_thread;
    int stale_wake_cpu = sched_drain_stale_retired_locked(cl, dead);
    sched_account_cpu_locked(cl->cpu_id, dead, dead != NULL);
    PagerRequestWaiter* pager_waiters[SCHED_PAGER_WAITERS_MAX] = { 0 };
    uint32_t waiter_count = 0;
    if (dead) {
        dead->exit_code = exit_code;
        sched_runq_remove_locked(dead);
        if (whole_group) {
            NevaThread* leader = thread_process_leader(dead);
            leader->tg_exiting = 1;
            for (int i = 0; i < g_sched_thread_count; i++) {
                NevaThread* member = g_sched_threads[i];
                if (!member || member == dead || member->tgid != leader->id
                    || member->state >= THREAD_DYING) {
                    continue;
                }
                uint32_t owner_cpu = sched_thread_owner_cpu_locked(member);
                if (member->state == THREAD_RUNNING && owner_cpu != THREAD_CPU_NONE) {
                    member->state = THREAD_DYING;
                    member->exit_code = exit_code;
                    member->running_cpu = owner_cpu;
                } else {
                    PagerRequestWaiter* pw = sched_stop_thread_locked(member, exit_code);
                    if (pw && waiter_count < SCHED_PAGER_WAITERS_MAX) {
                        pager_waiters[waiter_count++] = pw;
                    }
                }
            }
            if (dead->thread_group_leader != NULL && leader->state < THREAD_DYING) {
                uint32_t owner_cpu = sched_thread_owner_cpu_locked(leader);
                if (leader->state == THREAD_RUNNING && owner_cpu != THREAD_CPU_NONE) {
                    leader->state = THREAD_DYING;
                    leader->exit_code = exit_code;
                    leader->running_cpu = owner_cpu;
                } else if (leader->state < THREAD_ZOMBIE) {
                    PagerRequestWaiter* pw = sched_stop_thread_locked(leader, exit_code);
                    if (pw && waiter_count < SCHED_PAGER_WAITERS_MAX) {
                        pager_waiters[waiter_count++] = pw;
                    }
                }
            }
            PagerRequestWaiter* self_pw = sched_stop_thread_locked(dead, exit_code);
            if (self_pw && waiter_count < SCHED_PAGER_WAITERS_MAX) {
                pager_waiters[waiter_count++] = self_pw;
            }
        } else if (dead->thread_group_leader == NULL && dead->tg_live_threads > 1U) {
            // Leader exiting early via SYS_THREAD_EXIT while siblings remain alive.
            dead->tg_live_threads--;
            dead->tg_leader_exited_early = 1;
            dead->state = THREAD_ZOMBIE;
            dead->running_cpu = THREAD_CPU_NONE;
        } else {
            PagerRequestWaiter* self_pw = sched_stop_thread_locked(dead, exit_code);
            if (self_pw && waiter_count < SCHED_PAGER_WAITERS_MAX) {
                pager_waiters[waiter_count++] = self_pw;
            }
        }
        // The reaper must not release this stack until the CPU has resumed on
        // a different thread or its durable idle stack.
        cl->retired_thread = dead;
    }

    NevaThread* incoming = sched_dequeue_next_locked(cl->cpu_id);
    uint64_t target_sp = 0;
    uint64_t idle_sp = cl->idle_sp;
    if (incoming) {
        cl->current_thread = incoming;
        incoming->state = THREAD_RUNNING;
        incoming->running_cpu = cl->cpu_id;
        incoming->last_cpu = cl->cpu_id;
        __atomic_store_n(&incoming->on_cpu, 1U, __ATOMIC_RELEASE);
        if (cl->cpu_id < MAX_CPUS) {
            g_cpu_sched_stats[cl->cpu_id].context_switches++;
        }
        switch_ttbr0(incoming->address_space);
        sched_arm_running_timer_locked(cl->cpu_id);
        target_sp = incoming->kernel_sp;
    } else {
        cl->current_thread = NULL;
        switch_ttbr0(NULL);
    }
    spinlock_release(&g_sched_lock);
    ipc_rendezvous_release();
    sched_wake_idle_cpu_if_needed(stale_wake_cpu);
    if (incoming) {
        fp_context_restore(&incoming->fp_state);
        tls_context_restore(incoming->tls_base);
    } else {
        tls_context_restore(0);
    }
    for (uint32_t i = 0; i < waiter_count; i++) {
        sched_finish_pager_wait_cancel(pager_waiters[i]);
    }
    if (whole_group) irq_controller_send_reschedule();
    // Keep IRQs masked across both stack handoff paths. eret restores the
    // selected thread's PSTATE; the idle trampoline unmasks after switching
    // to the durable per-CPU stack.

    if (target_sp != 0) {
        restore_context_and_eret(target_sp);
    }
    scheduler_enter_idle_stack(idle_sp);
}

[[noreturn]] void scheduler_kill_current(int exit_code) {
    scheduler_exit_common(exit_code, 1);
}

[[noreturn]] void scheduler_exit_current_thread(int exit_code) {
    scheduler_exit_common(exit_code, 0);
}

void scheduler_start(void) {
    spinlock_init(&g_sched_lock);
    g_scheduler_active = 1;
    arch_cpu_send_event();

    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);

    if (g_sched_thread_count > 0) {
        CpuLocal* cl = cpulocal_get();
        // Start the highest-priority runnable thread
        NevaThread* first = sched_dequeue_next_locked(cl->cpu_id);
        if (!first) {
            spinlock_release(&g_sched_lock);
            spinlock_irq_restore(flags);
            LOG_ERROR0("PANIC: No alive threads to start.\n");
            while (1) arch_cpu_wait_event();
        }

        // Save the idle stack pointer so scheduler_switch() can return here
        // when all threads are blocked/dead (mirrors scheduler_idle()).
        cl->idle_sp = arch_read_stack_pointer();

        cl->current_thread = first;
        first->state = THREAD_RUNNING;
        first->running_cpu = cl->cpu_id;
        first->last_cpu = cl->cpu_id;
        __atomic_store_n(&first->on_cpu, 1U, __ATOMIC_RELEASE);
        if (cl->cpu_id < MAX_CPUS) {
            g_cpu_sched_stats[cl->cpu_id].last_state_ns = timekeeping_monotonic_ns();
        }

        // Switch TTBR0 if the first thread has its own address space
        switch_ttbr0(first->address_space);
        sched_arm_running_timer_locked(cl->cpu_id);
        uint64_t target_sp = first->kernel_sp;

        spinlock_release(&g_sched_lock);
        fp_context_restore(&first->fp_state);
        tls_context_restore(first->tls_base);
        // NOTE: do NOT restore IRQs here. Keep DAIF.I set so the timer
        // can't preempt us between this point and the eret. The eret to
        // EL0 with SPSR=0x340 will unmask IRQs at EL0.

        // Kick off the very first thread by forging a return from trap!
        restore_context_and_eret(target_sp);
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    while(1);
}

// Idle loop entry point for secondary CPUs.
// Waits for a runnable thread, then context-switches into it.
void scheduler_idle(void) {
    CpuLocal* cl = cpulocal_get();

    // Wait until the primary CPU has started the scheduler
    while (!g_scheduler_active) {
        arch_cpu_wait_event();
    }

    // Keep one stable resume point per CPU. scheduler_enter_idle_stack()
    // re-enters this function, so replacing idle_sp on every entry would walk
    // the boot stack downward until timer IRQ frames corrupt adjacent memory.
    if (cl->idle_sp == 0) {
        cl->idle_sp = arch_read_stack_pointer();
    }

    while (1) {
        sched_reap_deferred();
        // Check if there's a runnable thread
        uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
        if (cl->cpu_id < 32U) {
            g_sched_idle_cpu_mask &= ~(1U << cl->cpu_id);
        }
        if (cl->cpu_id < MAX_CPUS && g_cpu_sched_stats[cl->cpu_id].last_state_ns == 0) {
            g_cpu_sched_stats[cl->cpu_id].last_state_ns = timekeeping_monotonic_ns();
        }
        if (g_sched_thread_count > 0) {
            NevaThread* incoming = sched_dequeue_next_locked(cl->cpu_id);
            if (incoming) {
                sched_account_cpu_locked(cl->cpu_id, NULL, 0);
                if (cl->cpu_id < MAX_CPUS) {
                    g_cpu_sched_stats[cl->cpu_id].context_switches++;
                }
                cl->current_thread = incoming;
                incoming->state = THREAD_RUNNING;
                incoming->running_cpu = cl->cpu_id;
                incoming->last_cpu = cl->cpu_id;
                __atomic_store_n(&incoming->on_cpu, 1U, __ATOMIC_RELEASE);

                switch_ttbr0(incoming->address_space);
                sched_arm_running_timer_locked(cl->cpu_id);
                uint64_t target_sp = incoming->kernel_sp;
                spinlock_release(&g_sched_lock);

                fp_context_restore(&incoming->fp_state);
                tls_context_restore(incoming->tls_base);

                // Jump into the thread (doesn't return while thread runs;
                // scheduler_switch re-enters us on the stable idle stack).
                // Keep IRQs masked until eret restores the thread's PSTATE.
                restore_context_and_eret(target_sp);
            }
        }
        if (cl->cpu_id < 32U) {
            g_sched_idle_cpu_mask |= (1U << cl->cpu_id);
        }
        sched_arm_idle_timer_locked(cl->cpu_id);
        spinlock_release(&g_sched_lock);
        // Execute WFI with IRQs masked so any interrupt arriving after
        // releasing g_sched_lock still wakes WFI instead of causing a lost
        // wakeup when the timer is disarmed.
        arch_cpu_wait_interrupt();
        spinlock_irq_restore(flags);
    }
}
