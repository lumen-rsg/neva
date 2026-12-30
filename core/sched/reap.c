#include "sched_internal.h"
#include "arch_cpu.h"
#include "cpulocal.h"
#include "debug.h"
#include "device_resource.h"
#include "frame_grant.h"
#include "handle.h"
#include "ipc_buffer.h"
#include "irq_controller.h"
#include "mmu.h"
#include "service_runtime.h"
#include "shm.h"

// Complete outstanding calls when a server exits. Endpoint objects may remain
// reachable until registry/handle cleanup, but no caller may remain blocked on
// a scheduler identity that can no longer reply.
static void ipc_notify_peer_death_locked(uint32_t dead_pid) {
    for (int i = 0; i < g_sched_thread_count; i++) {
        NevaThread* peer = g_sched_threads[i];
        if (!peer || peer->id == dead_pid || peer->state >= THREAD_ZOMBIE) continue;

        if ((peer->state == THREAD_BLOCKED || peer->state == THREAD_STOPPED)
            && peer->ipc_state == IPC_CALLING
            && peer->ipc_peer == dead_pid) {
            if (peer->ipc_buf_paddr != 0) {
                ipc_buffer_release(peer->ipc_buf_paddr);
            }
            peer->ipc_buf_paddr = 0;
            peer->ipc_buf_len = 0;
            peer->ipc_buf_caller_va = 0;
            peer->ipc_transfer_handle = 0;
            peer->ipc_peer = 0;
            peer->ipc_state = IPC_NONE;
            ((TrapFrame*)peer->kernel_sp)->x[0] = (uint64_t)-1;
            sched_wait_reset_locked(peer);
            sched_make_runnable_locked(peer);
        }

        // A receiver may still have the dead caller's IPC page mapped while
        // it is processing the request. Tear that non-owning mapping down
        // before deferred process cleanup can release and reuse the frame.
        if (peer->ipc_peer == dead_pid) {
            ipc_window_unmap(peer);
            peer->ipc_peer = 0;
            peer->ipc_recv_async = 0;
            if (peer->ipc_state == IPC_RECEIVING) peer->ipc_state = IPC_NONE;
        }

        for (int slot_index = 0; slot_index < IPC_ASYNC_SLOTS; slot_index++) {
            AsyncIpcSlot* slot = &peer->async_slots[slot_index];
            if (slot->target_pid != dead_pid || slot->completed) continue;

            if (slot->buf_paddr != 0) ipc_buffer_release(slot->buf_paddr);
            slot->buf_paddr = 0;
            slot->buf_len = 0;
            slot->retval = (uint64_t)-1;
            slot->completed = 1;

            if ((peer->state == THREAD_BLOCKED || peer->state == THREAD_STOPPED)
                && peer->ipc_state == IPC_ASYNC_WAITING
                && (peer->ipc_wait_slot == 0xFF
                    || peer->ipc_wait_slot == (uint8_t)slot_index)) {
                ((TrapFrame*)peer->kernel_sp)->x[0] = (uint64_t)-1;
                slot->target_pid = 0;
                slot->completed = 0;
                if (peer->async_count > 0) peer->async_count--;
                peer->ipc_wait_slot = 0xFF;
                peer->ipc_state = IPC_NONE;
                sched_wait_reset_locked(peer);
                sched_make_runnable_locked(peer);
            }
        }
    }
}

PagerRequestWaiter* sched_stop_thread_locked(NevaThread* thread,
                                             int exit_code) {
    if (!thread || thread->state >= THREAD_ZOMBIE) return NULL;
    sched_runq_remove_locked(thread);
    ipc_notify_peer_death_locked(thread->id);
    PagerRequestWaiter* pager_waiter = sched_wait_cancel_locked(
        thread, NEVA_STATUS_CANCELLED, 0);
    thread->exit_code = exit_code;
    thread->running_cpu = THREAD_CPU_NONE;
    if (thread->thread_group_leader != NULL) {
        NevaThread* leader = thread->thread_group_leader;
        thread->state = THREAD_REAPABLE;
        thread->resources_released = 1;
        thread->reap_requested = 1;
        if (leader->tg_live_threads > 0) leader->tg_live_threads--;
        if (leader->tg_live_threads == 0 && leader->tg_leader_exited_early) {
            leader->exit_code = exit_code;
            leader->wait_sequence = g_sched_next_wait_sequence++;
            if (g_sched_next_wait_sequence == 0) g_sched_next_wait_sequence = 1;
            leader->state = sched_parent_alive_locked(leader)
                ? THREAD_ZOMBIE : THREAD_REAPABLE;
            leader->reap_requested = leader->state == THREAD_REAPABLE;
            service_process_stopped(leader, exit_code);
        }
        return pager_waiter;
    }

    if (thread->tg_live_threads > 0) thread->tg_live_threads--;
    thread->wait_sequence = g_sched_next_wait_sequence++;
    if (g_sched_next_wait_sequence == 0) g_sched_next_wait_sequence = 1;
    thread->state = sched_parent_alive_locked(thread)
        ? THREAD_ZOMBIE : THREAD_REAPABLE;
    thread->reap_requested = thread->state == THREAD_REAPABLE;
    service_process_stopped(thread, exit_code);

    // A dying parent can no longer wait. Detach living children and make
    // already-stopped children immediately reapable.
    for (int i = 0; i < g_sched_thread_count; i++) {
        NevaThread* child = g_sched_threads[i];
        if (!child || child->parent_pid != thread->id) continue;
        child->parent_pid = 0;
        child->child_report_head = 0;
        child->child_report_count = 0;
        if (child->state == THREAD_ZOMBIE) {
            child->state = THREAD_REAPABLE;
            child->reap_requested = 1;
        }
    }
    return pager_waiter;
}

static int release_thread_resources(NevaThread* thread) {
    if (!thread || thread->resources_released) return 0;

    // External mappings must be released while their address space still
    // exists. Neither path depends on a live capability handle.
    service_bootstrap_catalog_release_owner(thread->id);
    shm_unmap_all(thread);
    frame_grant_unmap_all(thread);
    device_resource_unmap_all(thread);
    ipc_buffer_cleanup_thread(thread);
    process_handle_release_all(thread);

    AddressSpace* address_space = thread->address_space;
    if (address_space) {
        if (mmu_destroy_address_space(address_space) == NEVA_STATUS_OK) {
            thread->address_space = NULL;
            kfree(address_space);
        } else {
            // Retain the scheduler-owned pointer and retry on a later reap pass.
            LOG_ERROR0("VM: reaper deferred by a live address-space pin\n");
            return -1;
        }
    }
    service_process_resources_released(thread);
    return 0;
}

void scheduler_complete_handoff(void) {
    if (!g_scheduler_active) return;
    CpuLocal* cpu = cpulocal_get();
    if (!cpu || cpu->retired_thread == NULL) return;

    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    NevaThread* retired = cpu->retired_thread;
    cpu->retired_thread = NULL;
    int need_reap = (retired && retired->state >= THREAD_ZOMBIE);
    int wake_cpu = -1;
    if (retired && retired != cpu->current_thread) {
        __atomic_store_n(&retired->on_cpu, 0U, __ATOMIC_RELEASE);
        if (retired->state == THREAD_READY) {
            sched_runq_enqueue_locked(retired);
            wake_cpu = sched_pick_idle_cpu_for_thread_locked(retired);
        }
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);

    sched_wake_idle_cpu_if_needed(wake_cpu);
    if (need_reap) {
        sched_reap_deferred();
    }
}

void sched_reap_deferred(void) {
    CpuLocal* cpu = cpulocal_get();

    for (;;) {
        uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
        // Crossing into the reaper on this CPU proves its prior exception
        // stack has been abandoned. Synchronize the handoff with other CPUs'
        // sched_thread_handed_off_locked() scans under the same lock.
        int wake_cpu = -1;
        if (cpu && cpu->retired_thread) {
            NevaThread* retired = cpu->retired_thread;
            cpu->retired_thread = NULL;
            if (retired != cpu->current_thread) {
                __atomic_store_n(&retired->on_cpu, 0U, __ATOMIC_RELEASE);
                if (retired->state == THREAD_READY) {
                    sched_runq_enqueue_locked(retired);
                    wake_cpu = sched_pick_idle_cpu_for_thread_locked(retired);
                }
            }
        }
        NevaThread* candidate = NULL;
        int needs_resource_release = 0;
        for (int i = 0; i < g_sched_thread_count; i++) {
            NevaThread* thread = g_sched_threads[i];
            if (!thread || thread->state < THREAD_ZOMBIE
                || thread->lifecycle_refs != 0
                || sched_thread_handed_off_locked(thread)
                || (!thread->thread_group_leader
                    && (thread->tg_live_threads > 0
                        || thread->tg_unreaped_siblings > 0))
                || (thread->resources_released
                    && thread->state != THREAD_REAPABLE)) {
                continue;
            }
            thread->lifecycle_refs = 1; // Private reaper pin.
            candidate = thread;
            needs_resource_release = !thread->resources_released;
            break;
        }
        spinlock_release(&g_sched_lock);
        spinlock_irq_restore(flags);
        sched_wake_idle_cpu_if_needed(wake_cpu);
        if (!candidate) return;

        if (candidate->thread_group_leader != NULL) {
            frame_grant_unmap_all(candidate);
        } else if (needs_resource_release
                   && release_thread_resources(candidate) < 0) {
            flags = spinlock_acquire_irqsave(&g_sched_lock);
            candidate->lifecycle_refs--;
            spinlock_release(&g_sched_lock);
            spinlock_irq_restore(flags);
            return;
        }

        int free_thread = 0;
        flags = spinlock_acquire_irqsave(&g_sched_lock);
        candidate->resources_released = 1;
        candidate->lifecycle_refs--;
        DeferredWaitCompletion completion = { 0 };
        if (candidate->thread_group_leader == NULL) {
            if (needs_resource_release) sched_notify_sigchld_locked(candidate);
            sched_complete_parent_wait_locked(candidate, &completion);
        }
        NevaThread* reaped = completion.child ? completion.child : candidate;
        if (reaped->state == THREAD_REAPABLE
            && reaped->lifecycle_refs == 0
            && !sched_thread_handed_off_locked(reaped)) {
            int slot = -1;
            int32_t hint = reaped->sched_index;
            if (hint >= 0 && hint < g_sched_thread_count
                && g_sched_threads[hint] == reaped) {
                slot = hint;
            } else {
                for (int i = 0; i < g_sched_thread_count; i++) {
                    if (g_sched_threads[i] == reaped) {
                        slot = i;
                        break;
                    }
                }
            }
            if (slot >= 0) {
                if (reaped->thread_group_leader
                    && reaped->thread_group_leader->tg_unreaped_siblings > 0) {
                    reaped->thread_group_leader->tg_unreaped_siblings--;
                }
                g_sched_threads[slot] = NULL;
                reaped->sched_index = -1;
                free_thread = 1;
            }
        }
        spinlock_release(&g_sched_lock);
        spinlock_irq_restore(flags);

        if (free_thread) {
            kfree_thread_owned(reaped);
        }
        if (completion.parent) {
            int wake_cpu = -1;
            flags = spinlock_acquire_irqsave(&g_sched_lock);
            if ((completion.parent->state == THREAD_BLOCKED
                 || completion.parent->state == THREAD_STOPPED)
                && completion.parent->wait.reason == BLOCK_REASON_NONE) {
                sched_make_runnable_locked(completion.parent);
                wake_cpu = sched_pick_idle_cpu_locked();
            }
            completion.parent->lifecycle_refs--;
            spinlock_release(&g_sched_lock);
            spinlock_irq_restore(flags);
            arch_cpu_send_event();
            sched_wake_idle_cpu_if_needed(wake_cpu);
        }
    }
}

static int scheduler_request_kill_cause(uint32_t pid, int exit_code, uint32_t signal_number) {
    // IPC state always nests outside scheduler state. This prevents teardown
    // from racing a call/reply transition without introducing a lock-order
    // inversion with IPC paths that lifecycle-pin or unblock threads.
    uint64_t ipc_flags = ipc_rendezvous_lock();
    (void)spinlock_acquire_irqsave(&g_sched_lock);
    int result = -1;
    PagerRequestWaiter* pager_waiters[SCHED_PAGER_WAITERS_MAX] = { 0 };
    uint32_t waiter_count = 0;
    NevaThread* target = NULL;
    for (int i = 0; i < g_sched_thread_count; i++) {
        NevaThread* candidate = g_sched_threads[i];
        if (candidate && candidate->id == pid && candidate->state < THREAD_DYING) {
            target = candidate;
            break;
        }
    }
    if (target) {
        NevaThread* leader = thread_process_leader(target);
        leader->tg_exiting = 1;
        for (int i = 0; i < g_sched_thread_count; i++) {
            NevaThread* member = g_sched_threads[i];
            if (!member || member->tgid != leader->id || member->state >= THREAD_DYING) {
                continue;
            }
            member->exit_signal = signal_number;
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
        result = 0;
    }
    spinlock_release(&g_sched_lock);
    ipc_rendezvous_unlock(ipc_flags);
    for (uint32_t i = 0; i < waiter_count; i++) {
        sched_finish_pager_wait_cancel(pager_waiters[i]);
    }
    if (result == 0) {
        irq_controller_send_reschedule();
        arch_cpu_send_event();
    }
    return result;
}

int scheduler_request_kill(uint32_t pid, int exit_code) {
    return scheduler_request_kill_cause(pid, exit_code, 0);
}

int scheduler_request_signal_kill(uint32_t pid, int signal_number) {
    if (signal_number <= 0 || signal_number >= NSIG) return -1;
    return scheduler_request_kill_cause(pid, 128 + signal_number, (uint32_t)signal_number);
}

int scheduler_resume_thread(uint32_t pid) {
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    int result = -1;
    int wake_cpu = -1;
    for (int i = 0; i < g_sched_thread_count; i++) {
        NevaThread* target = g_sched_threads[i];
        if (!target || target->id != pid || target->state != THREAD_BLOCKED
            || target->wait.reason != BLOCK_REASON_NONE) {
            continue;
        }
        target->state = THREAD_READY;
        sched_runq_enqueue_locked(target);
        wake_cpu = sched_pick_idle_cpu_for_thread_locked(target);
        result = 0;
        break;
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    if (result == 0) {
        arch_cpu_send_event();
        sched_wake_idle_cpu_if_needed(wake_cpu);
    }
    return result;
}
