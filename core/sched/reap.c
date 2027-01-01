#include "sched_internal.h"
#include "arch_cpu.h"
#include "arch_trap.h"
#include "cpulocal.h"
#include "debug.h"
#include "device_resource.h"
#include "frame_grant.h"
#include "handle.h"
#include "ipc_buffer.h"
#include "irq_controller.h"
#include "mmu.h"
#include "panic.h"
#include "service_runtime.h"
#include "shm.h"
#include "timekeeping.h"

#define KREAPER_PID        2U
#define KREAPER_STACK_SIZE 16384U

typedef struct {
    _Alignas(64) uint32_t pending;
} SchedReapPendingLine;

_Static_assert(sizeof(SchedReapPendingLine) == 64U,
               "SchedReapPendingLine must occupy one cacheline");

static NevaThread* g_reap_head = NULL;
static NevaThread* g_reap_tail = NULL;
static SchedReapPendingLine g_reap_pending_line;
static NevaThread* g_kreaper = NULL;

uint32_t sched_reap_pending_count(void) {
    return __atomic_load_n(&g_reap_pending_line.pending, __ATOMIC_ACQUIRE);
}

// Caller holds g_sched_lock (Level 1).
void sched_reap_enqueue_locked(NevaThread* thread) {
    if (!thread || thread->reap_queued) return;
    thread->reap_queued = 1U;
    thread->reap_next = NULL;
    if (g_reap_tail) {
        g_reap_tail->reap_next = thread;
    } else {
        g_reap_head = thread;
    }
    g_reap_tail = thread;
    __atomic_fetch_add(&g_reap_pending_line.pending, 1U, __ATOMIC_SEQ_CST);
}

// Caller holds g_sched_lock (Level 1).
void sched_reap_remove_locked(NevaThread* thread) {
    if (!thread || !thread->reap_queued) return;
    NevaThread* prev = NULL;
    NevaThread* cur = g_reap_head;
    while (cur) {
        if (cur == thread) {
            if (prev) prev->reap_next = cur->reap_next;
            else g_reap_head = cur->reap_next;
            if (g_reap_tail == cur) g_reap_tail = prev;
            cur->reap_next = NULL;
            cur->reap_queued = 0U;
            __atomic_fetch_sub(&g_reap_pending_line.pending, 1U, __ATOMIC_RELEASE);
            return;
        }
        prev = cur;
        cur = cur->reap_next;
    }
    thread->reap_next = NULL;
    thread->reap_queued = 0U;
}

// Wake dedicated kreaper kernel thread without acquiring g_sched_lock (NV-C11).
void sched_wake_kreaper(void) {
    NevaThread* kr = __atomic_load_n(&g_kreaper, __ATOMIC_ACQUIRE);
    if (!kr || !__atomic_load_n(&g_scheduler_active, __ATOMIC_ACQUIRE)) return;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (__atomic_load_n(&kr->state, __ATOMIC_ACQUIRE) != THREAD_BLOCKED) return;

    int wake_cpu = -1;
    uint64_t flags = spinlock_acquire_irqsave(&kr->state_lock);
    if (kr->state == THREAD_BLOCKED) {
        uint64_t now_ns = (kr->priority == THREAD_PRIORITY_LOW)
            ? timekeeping_monotonic_ns() : 0ULL;
        sched_make_runnable_state_locked(kr, now_ns);
        if (kr->state == THREAD_READY) {
            wake_cpu = sched_pick_idle_cpu_for_thread(kr);
        }
    }
    spinlock_release(&kr->state_lock);
    spinlock_irq_restore(flags);
    sched_wake_idle_cpu_if_needed(wake_cpu);
}

// Complete outstanding calls when a server exits. Endpoint objects may remain
// reachable until registry/handle cleanup, but no caller may remain blocked on
// a scheduler identity that can no longer reply.
void sched_notify_ipc_peer_death_locked(uint32_t dead_pid) {
    uint64_t now_ns = 0ULL;
    for (int i = 0; i < g_sched_thread_count; i++) {
        NevaThread* peer = g_sched_threads[i];
        if (!peer || peer->id == dead_pid) continue;
        if (__atomic_load_n(&peer->state, __ATOMIC_ACQUIRE) >= THREAD_ZOMBIE) continue;

        spinlock_acquire(&peer->state_lock);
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
            peer->ipc_reply_x[0] = (uint64_t)-1;
            __atomic_store_n(&peer->ipc_reply_staged, 1U, __ATOMIC_RELEASE);
            sched_deadline_unlink_state_locked(peer);
            sched_wait_reset_state_locked(peer);
            if (now_ns == 0ULL && peer->priority == THREAD_PRIORITY_LOW) {
                now_ns = timekeeping_monotonic_ns();
            }
            sched_make_runnable_state_locked(peer, now_ns);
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
                peer->ipc_reply_x[0] = (uint64_t)-1;
                __atomic_store_n(&peer->ipc_reply_staged, 1U, __ATOMIC_RELEASE);
                slot->target_pid = 0;
                slot->completed = 0;
                if (peer->async_count > 0) peer->async_count--;
                peer->ipc_wait_slot = 0xFF;
                peer->ipc_state = IPC_NONE;
                sched_deadline_unlink_state_locked(peer);
                sched_wait_reset_state_locked(peer);
                if (now_ns == 0ULL && peer->priority == THREAD_PRIORITY_LOW) {
                    now_ns = timekeeping_monotonic_ns();
                }
                sched_make_runnable_state_locked(peer, now_ns);
            }
        }
        spinlock_release(&peer->state_lock);
    }
}

static void sched_detach_children_locked(NevaThread* leader) {
    if (!leader) return;
    for (int i = 0; i < g_sched_thread_count; i++) {
        NevaThread* child = g_sched_threads[i];
        if (!child || child->parent_pid != leader->id) continue;
        child->parent_pid = 0;
        child->child_report_head = 0;
        child->child_report_count = 0;
        if (__atomic_load_n(&child->state, __ATOMIC_ACQUIRE) == THREAD_ZOMBIE) {
            spinlock_acquire(&child->state_lock);
            if (child->state == THREAD_ZOMBIE) {
                __atomic_store_n(&child->state, THREAD_REAPABLE, __ATOMIC_RELEASE);
                child->reap_requested = 1;
            }
            spinlock_release(&child->state_lock);
            sched_reap_enqueue_locked(child);
        }
    }
}

// Caller holds g_sched_lock (Level 1) and does NOT hold thread->state_lock.
PagerRequestWaiter* sched_stop_thread_locked(NevaThread* thread,
                                             int exit_code) {
    if (!thread || __atomic_load_n(&thread->state, __ATOMIC_ACQUIRE) >= THREAD_ZOMBIE) {
        return NULL;
    }

    spinlock_acquire(&thread->state_lock);
    sched_runq_remove_state_locked(thread);
    spinlock_release(&thread->state_lock);

    sched_notify_ipc_peer_death_locked(thread->id);
    PagerRequestWaiter* pager_waiter = sched_wait_cancel_sched_locked(
        thread, NEVA_STATUS_CANCELLED, 0);

    // When a sibling is taking over via multi-threaded exec(), the leader is
    // parked off-CPU instead of torn down so the process identity, handles,
    // and NevaProcessObject remain intact across the exec handoff.
    if (thread->thread_group_leader == NULL && thread->tg_exec_reviving) {
        spinlock_acquire(&thread->state_lock);
        __atomic_store_n(&thread->running_cpu, THREAD_CPU_NONE, __ATOMIC_RELEASE);
        __atomic_store_n(&thread->state, THREAD_BLOCKED, __ATOMIC_RELEASE);
        spinlock_release(&thread->state_lock);
        return pager_waiter;
    }

    thread->exit_code = exit_code;
    if (thread->thread_group_leader != NULL) {
        NevaThread* leader = thread->thread_group_leader;
        spinlock_acquire(&thread->state_lock);
        __atomic_store_n(&thread->running_cpu, THREAD_CPU_NONE, __ATOMIC_RELEASE);
        __atomic_store_n(&thread->state, THREAD_REAPABLE, __ATOMIC_RELEASE);
        spinlock_release(&thread->state_lock);
        thread->resources_released = 1;
        thread->reap_requested = 1;
        sched_reap_enqueue_locked(thread);

        if (leader->tg_live_threads > 0) leader->tg_live_threads--;
        if (leader->tg_live_threads == 0 && leader->tg_leader_exited_early) {
            leader->exit_code = exit_code;
            if (thread->exit_signal != 0U) {
                leader->exit_signal = thread->exit_signal;
            }
            leader->wait_sequence = g_sched_next_wait_sequence++;
            if (g_sched_next_wait_sequence == 0) g_sched_next_wait_sequence = 1;
            ThreadState leader_next = sched_parent_alive_locked(leader)
                ? THREAD_ZOMBIE : THREAD_REAPABLE;
            spinlock_acquire(&leader->state_lock);
            __atomic_store_n(&leader->state, leader_next, __ATOMIC_RELEASE);
            spinlock_release(&leader->state_lock);
            leader->reap_requested = leader_next == THREAD_REAPABLE;
            service_process_stopped(leader, exit_code);
            sched_reap_enqueue_locked(leader);
            sched_detach_children_locked(leader);
        }
        return pager_waiter;
    }

    if (thread->tg_live_threads > 0) thread->tg_live_threads--;
    thread->wait_sequence = g_sched_next_wait_sequence++;
    if (g_sched_next_wait_sequence == 0) g_sched_next_wait_sequence = 1;
    ThreadState next_state = sched_parent_alive_locked(thread)
        ? THREAD_ZOMBIE : THREAD_REAPABLE;

    spinlock_acquire(&thread->state_lock);
    __atomic_store_n(&thread->running_cpu, THREAD_CPU_NONE, __ATOMIC_RELEASE);
    __atomic_store_n(&thread->state, next_state, __ATOMIC_RELEASE);
    spinlock_release(&thread->state_lock);
    thread->reap_requested = next_state == THREAD_REAPABLE;
    service_process_stopped(thread, exit_code);
    sched_reap_enqueue_locked(thread);

    // A dying parent can no longer wait. Detach living children and make
    // already-stopped children immediately reapable.
    sched_detach_children_locked(thread);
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

// Fast lockless-of-g_sched_lock handoff completion invoked from the assembly
// trap epilogue right after installing the incoming thread's kernel stack.
// Heavy teardown is offloaded to kreaper (NV-C11).
__attribute__((used)) void scheduler_complete_handoff(void) {
    if (!__atomic_load_n(&g_scheduler_active, __ATOMIC_ACQUIRE)) return;
    CpuLocal* cpu = cpulocal_get();
    if (!cpu || cpu->retired_thread == NULL) return;

    NevaThread* retired = cpu->retired_thread;
    cpu->retired_thread = NULL;
    int need_reap = 0;
    int wake_cpu = -1;

    if (retired && retired != cpu->current_thread) {
        uint64_t flags = spinlock_acquire_irqsave(&retired->state_lock);
        __atomic_store_n(&retired->on_cpu, 0U, __ATOMIC_RELEASE);
        ThreadState st = retired->state;
        if (st == THREAD_READY) {
            uint64_t now_ns = (retired->priority == THREAD_PRIORITY_LOW)
                ? timekeeping_monotonic_ns() : 0ULL;
            sched_runq_enqueue_state_locked(retired, now_ns);
            wake_cpu = sched_pick_idle_cpu_for_thread(retired);
        } else if (st >= THREAD_ZOMBIE) {
            need_reap = 1;
        }
        spinlock_release(&retired->state_lock);
        spinlock_irq_restore(flags);
    }

    sched_wake_idle_cpu_if_needed(wake_cpu);
    if (need_reap) {
        sched_wake_kreaper();
    }
}

static uint32_t thread_process_id_reap(const NevaThread* t) {
    if (!t) return 0U;
    const NevaThread* leader = t->thread_group_leader ? t->thread_group_leader : t;
    return leader->id;
}

// Reap at most one eligible zombie/reapable thread from the intrusive reap queue.
// When match_parent != NULL, only considers children of match_parent.
// Returns 1 if a thread was processed (resources released or freed), else 0.
int sched_reap_one_sync(NevaThread* match_parent) {
    if (sched_reap_pending_count() == 0U) return 0;

    uint32_t match_pid = match_parent ? thread_process_id_reap(match_parent) : 0U;
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    NevaThread* candidate = NULL;
    int needs_resource_release = 0;

    NevaThread* prev = NULL;
    NevaThread* cur = g_reap_head;
    while (cur) {
        NevaThread* next = cur->reap_next;
        ThreadState st = __atomic_load_n(&cur->state, __ATOMIC_ACQUIRE);

        // Drop already-released zombies still waiting on a live parent's wait()
        // so kreaper sleeps instead of rescanning them.
        if (st == THREAD_ZOMBIE && cur->resources_released) {
            if (prev) prev->reap_next = next;
            else g_reap_head = next;
            if (g_reap_tail == cur) g_reap_tail = prev;
            cur->reap_next = NULL;
            cur->reap_queued = 0U;
            __atomic_fetch_sub(&g_reap_pending_line.pending, 1U, __ATOMIC_RELEASE);
            cur = next;
            continue;
        }

        if ((match_pid != 0U && cur->parent_pid != match_pid)
            || st < THREAD_ZOMBIE
            || __atomic_load_n(&cur->lifecycle_refs, __ATOMIC_ACQUIRE) != 0U
            || sched_thread_handed_off(cur)
            || (!cur->thread_group_leader
                && (cur->tg_live_threads > 0U || cur->tg_unreaped_siblings > 0U))) {
            prev = cur;
            cur = next;
            continue;
        }

        // Unlink candidate from reap queue and take private reaper lifecycle pin.
        if (prev) prev->reap_next = next;
        else g_reap_head = next;
        if (g_reap_tail == cur) g_reap_tail = prev;
        cur->reap_next = NULL;
        cur->reap_queued = 0U;
        __atomic_fetch_sub(&g_reap_pending_line.pending, 1U, __ATOMIC_RELEASE);

        __atomic_fetch_add(&cur->lifecycle_refs, 1U, __ATOMIC_ACQ_REL);
        candidate = cur;
        needs_resource_release = !cur->resources_released;
        break;
    }

    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    if (!candidate) return 0;

    if (candidate->thread_group_leader != NULL) {
        frame_grant_unmap_all(candidate);
    } else if (needs_resource_release
               && release_thread_resources(candidate) < 0) {
        flags = spinlock_acquire_irqsave(&g_sched_lock);
        __atomic_fetch_sub(&candidate->lifecycle_refs, 1U, __ATOMIC_ACQ_REL);
        sched_reap_enqueue_locked(candidate);
        spinlock_release(&g_sched_lock);
        spinlock_irq_restore(flags);
        return 0;
    }

    int free_thread = 0;
    int wake_reaper_again = 0;
    flags = spinlock_acquire_irqsave(&g_sched_lock);
    candidate->resources_released = 1;
    __atomic_fetch_sub(&candidate->lifecycle_refs, 1U, __ATOMIC_ACQ_REL);
    DeferredWaitCompletion completion = { 0 };
    if (candidate->thread_group_leader == NULL) {
        if (needs_resource_release) sched_notify_sigchld_locked(candidate);
        sched_complete_parent_wait_locked(candidate, &completion);
    }

    NevaThread* reaped = completion.child ? completion.child : candidate;
    ThreadState reaped_state = __atomic_load_n(&reaped->state, __ATOMIC_ACQUIRE);
    if (reaped_state == THREAD_REAPABLE) {
        if (__atomic_load_n(&reaped->lifecycle_refs, __ATOMIC_ACQUIRE) == 0U
            && !sched_thread_handed_off(reaped)) {
            sched_reap_remove_locked(reaped);
            if (reaped->thread_group_leader) {
                NevaThread* leader = reaped->thread_group_leader;
                if (leader->tg_unreaped_siblings > 0U) {
                    leader->tg_unreaped_siblings--;
                    if (leader->tg_unreaped_siblings == 0U
                        && leader->tg_live_threads == 0U
                        && __atomic_load_n(&leader->state, __ATOMIC_ACQUIRE) >= THREAD_ZOMBIE) {
                        sched_reap_enqueue_locked(leader);
                        wake_reaper_again = 1;
                    }
                }
            }
            sched_registry_remove_slot_locked(reaped);
            free_thread = 1;
        } else {
            sched_reap_enqueue_locked(reaped);
        }
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);

    if (free_thread) {
        kfree_thread_owned(reaped);
    }
    if (completion.parent) {
        int wake_cpu = -1;
        flags = spinlock_acquire_irqsave(&completion.parent->state_lock);
        if ((completion.parent->state == THREAD_BLOCKED
             || completion.parent->state == THREAD_STOPPED)
            && completion.parent->wait.reason == BLOCK_REASON_NONE) {
            uint64_t now_ns = (completion.parent->priority == THREAD_PRIORITY_LOW)
                ? timekeeping_monotonic_ns() : 0ULL;
            sched_make_runnable_state_locked(completion.parent, now_ns);
            if (completion.parent->state == THREAD_READY) {
                wake_cpu = sched_pick_idle_cpu_for_thread(completion.parent);
            }
        }
        spinlock_release(&completion.parent->state_lock);
        spinlock_irq_restore(flags);
        sched_thread_unpin_ref(completion.parent);
        sched_wake_idle_cpu_if_needed(wake_cpu);
    }
    if (wake_reaper_again) {
        sched_wake_kreaper();
    }
    return 1;
}

void sched_reap_deferred(void) {
    while (sched_reap_one_sync(NULL)) {
    }
}

[[noreturn]] static void kreaper_main(uint64_t arg) {
    (void)arg;
    NevaThread* self = scheduler_current_thread();
    for (;;) {
        int did_work = 0;
        while (sched_reap_one_sync(NULL)) {
            did_work = 1;
        }
        if (sched_reap_pending_count() > 0U) {
            // Remaining queued zombies are temporarily pinned (on_cpu,
            // lifecycle_refs, or live AS pin). Yield briefly instead of spinning.
            arch_kernel_sleep_ms(did_work ? 0 : 1);
            continue;
        }

        // Park event-driven until sched_wake_kreaper() wakes us.
        uint64_t flags = spinlock_acquire_irqsave(&self->state_lock);
        __atomic_store_n(&self->state, THREAD_BLOCKED, __ATOMIC_SEQ_CST);
        if (sched_reap_pending_count() != 0U) {
            __atomic_store_n(&self->state, THREAD_RUNNING, __ATOMIC_RELEASE);
            spinlock_release(&self->state_lock);
            spinlock_irq_restore(flags);
            continue;
        }
        spinlock_release(&self->state_lock);
        spinlock_irq_restore(flags);

        arch_kernel_sleep_ms(0);
        // On architectures where arch_kernel_sleep_ms(0) is a no-op (MIPS32),
        // halt briefly until the next timer/IPI tick preempts us cleanly.
        if (__atomic_load_n(&self->state, __ATOMIC_ACQUIRE) == THREAD_BLOCKED) {
            arch_cpu_wait_interrupt();
        }
    }
}

void scheduler_init_reaper(void) {
    if (__atomic_load_n(&g_kreaper, __ATOMIC_ACQUIRE) != NULL) return;

    NevaThread* t = (NevaThread*)kmalloc(sizeof(NevaThread));
    uint8_t* stack = (uint8_t*)kmalloc(KREAPER_STACK_SIZE);
    if (!t || !stack) {
        panic_now("kreaper-allocation");
    }

    object_init(&t->base, NULL);
    t->id = KREAPER_PID;
    t->tgid = KREAPER_PID;
    t->parent_pid = 0;
    t->priority = THREAD_PRIORITY_LOW;
    t->address_space = NULL;
    t->k_stack = stack;
    thread_set_comm_from_argv(t, NULL, 0, "kreaper");

    TrapFrame* frame = (TrapFrame*)(stack + KREAPER_STACK_SIZE - sizeof(TrapFrame));
    arch_trap_frame_init_kernel(frame, (uintptr_t)kreaper_main, 0);
    t->kernel_sp = (uint64_t)frame;

    if (scheduler_add_thread_mode(t, 1) < 0) {
        panic_now("kreaper-publication");
    }
    __atomic_store_n(&g_kreaper, t, __ATOMIC_RELEASE);
}

static int scheduler_request_kill_cause(uint32_t pid, int exit_code,
                                        uint32_t signal_number) {
    // IPC state always nests outside scheduler state.
    uint64_t ipc_flags = ipc_rendezvous_lock();
    (void)spinlock_acquire_irqsave(&g_sched_lock);
    int result = -1;
    int need_reap = 0;
    PagerRequestWaiter* pager_waiters[SCHED_PAGER_WAITERS_MAX] = { 0 };
    uint32_t waiter_count = 0;

    NevaThread* target = sched_lookup_pid_locked(pid);
    if (target) {
        ThreadState st = __atomic_load_n(&target->state, __ATOMIC_ACQUIRE);
        int early_live_leader = target->thread_group_leader == NULL
            && __atomic_load_n(&target->tg_leader_exited_early, __ATOMIC_ACQUIRE) != 0U
            && __atomic_load_n(&target->tg_live_threads, __ATOMIC_ACQUIRE) > 0U;
        if (target == g_kreaper || target->address_space == NULL
            || (st >= THREAD_DYING && !early_live_leader)) {
            target = NULL;
        }
    }

    if (target) {
        NevaThread* leader = thread_process_leader(target);
        leader->tg_exiting = 1;
        leader->tg_exec_reviving = 0;
        if (leader->tg_leader_exited_early) {
            leader->exit_code = exit_code;
            leader->exit_signal = signal_number;
        }
        for (int i = 0; i < g_sched_thread_count; i++) {
            NevaThread* member = g_sched_threads[i];
            if (!member || member->tgid != leader->id) continue;

            spinlock_acquire(&member->state_lock);
            if (member->state >= THREAD_DYING) {
                spinlock_release(&member->state_lock);
                continue;
            }
            member->exit_signal = signal_number;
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
                need_reap = 1;
            }
        }
        result = 0;
    }

    spinlock_release(&g_sched_lock);
    ipc_rendezvous_unlock(ipc_flags);
    for (uint32_t i = 0; i < waiter_count; i++) {
        sched_finish_pager_wait_cancel(pager_waiters[i]);
    }
    if (need_reap) {
        sched_wake_kreaper();
    }
    if (result == 0) {
        irq_controller_send_reschedule();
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
    NevaThread* target = sched_lookup_pid_locked(pid);
    if (target) {
        spinlock_acquire(&target->state_lock);
        if (target->state == THREAD_BLOCKED
            && target->wait.reason == BLOCK_REASON_NONE) {
            __atomic_store_n(&target->state, THREAD_READY, __ATOMIC_RELEASE);
            uint64_t now_ns = (target->priority == THREAD_PRIORITY_LOW)
                ? timekeeping_monotonic_ns() : 0ULL;
            sched_runq_enqueue_state_locked(target, now_ns);
            wake_cpu = sched_pick_idle_cpu_for_thread(target);
            result = 0;
        }
        spinlock_release(&target->state_lock);
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    if (result == 0) {
        sched_wake_idle_cpu_if_needed(wake_cpu);
    }
    return result;
}

int scheduler_exec_quiesce_group(NevaThread* current) {
    if (!current) return -1;
    NevaThread* leader = thread_process_leader(current);
    if (!leader || !leader->address_space) return -1;

    PagerRequestWaiter* pager_waiters[SCHED_PAGER_WAITERS_MAX] = { 0 };
    uint32_t waiter_count = 0U;
    int need_ipi = 0;
    int fast_ok = 0;

    uint64_t ipc_flags = ipc_rendezvous_lock();
    (void)spinlock_acquire_irqsave(&g_sched_lock);
    if (leader->tg_exiting || leader->tg_exec_in_progress) {
        spinlock_release(&g_sched_lock);
        ipc_rendezvous_unlock(ipc_flags);
        return -1;
    }
    leader->tg_exec_in_progress = 1U;
    if (current == leader && leader->tg_live_threads <= 1U
        && leader->tg_unreaped_siblings == 0U) {
        fast_ok = 1;
    } else {
        if (current != leader) {
            leader->tg_exec_reviving = 1U;
        }
        for (int i = 0; i < g_sched_thread_count; i++) {
            NevaThread* member = g_sched_threads[i];
            if (!member || member == current || member->tgid != leader->id) {
                continue;
            }
            if (member == leader) {
                if (leader->tg_leader_exited_early
                    || __atomic_load_n(&leader->state, __ATOMIC_ACQUIRE) >= THREAD_ZOMBIE) {
                    continue;
                }
                spinlock_acquire(&leader->state_lock);
                uint32_t owner_cpu = sched_thread_owner_cpu(leader);
                if (leader->state == THREAD_RUNNING && owner_cpu != THREAD_CPU_NONE) {
                    __atomic_store_n(&leader->state, THREAD_DYING, __ATOMIC_RELEASE);
                    __atomic_store_n(&leader->running_cpu, owner_cpu, __ATOMIC_RELEASE);
                    need_ipi = 1;
                    spinlock_release(&leader->state_lock);
                } else {
                    sched_runq_remove_state_locked(leader);
                    __atomic_store_n(&leader->running_cpu, THREAD_CPU_NONE, __ATOMIC_RELEASE);
                    __atomic_store_n(&leader->state, THREAD_BLOCKED, __ATOMIC_RELEASE);
                    spinlock_release(&leader->state_lock);
                    sched_notify_ipc_peer_death_locked(leader->id);
                    PagerRequestWaiter* pw = sched_wait_cancel_sched_locked(
                        leader, NEVA_STATUS_CANCELLED, 0);
                    if (pw && waiter_count < SCHED_PAGER_WAITERS_MAX) {
                        pager_waiters[waiter_count++] = pw;
                    }
                }
                continue;
            }

            spinlock_acquire(&member->state_lock);
            if (member->state >= THREAD_DYING) {
                spinlock_release(&member->state_lock);
                continue;
            }
            uint32_t owner_cpu = sched_thread_owner_cpu(member);
            if (member->state == THREAD_RUNNING && owner_cpu != THREAD_CPU_NONE) {
                __atomic_store_n(&member->state, THREAD_DYING, __ATOMIC_RELEASE);
                member->exit_code = 0;
                __atomic_store_n(&member->running_cpu, owner_cpu, __ATOMIC_RELEASE);
                need_ipi = 1;
                spinlock_release(&member->state_lock);
            } else {
                spinlock_release(&member->state_lock);
                PagerRequestWaiter* pw = sched_stop_thread_locked(member, 0);
                if (pw && waiter_count < SCHED_PAGER_WAITERS_MAX) {
                    pager_waiters[waiter_count++] = pw;
                }
            }
        }
    }
    spinlock_release(&g_sched_lock);
    ipc_rendezvous_unlock(ipc_flags);

    for (uint32_t i = 0; i < waiter_count; i++) {
        sched_finish_pager_wait_cancel(pager_waiters[i]);
    }
    if (fast_ok) return 0;
    if (need_ipi) irq_controller_send_reschedule();

    int need_reap = 0;
    for (;;) {
        int still_active = 0;
        int aborted = 0;
        int send_ipi = 0;
        NevaThread* detach_list[64] = { 0 };
        uint32_t detach_count = 0U;

        uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
        if (leader->tg_exiting) {
            aborted = 1;
        } else {
            for (int i = 0; i < g_sched_thread_count; i++) {
                NevaThread* member = g_sched_threads[i];
                if (!member || member == current || member->tgid != leader->id) {
                    continue;
                }
                if (member == leader) {
                    ThreadState lst = __atomic_load_n(&leader->state, __ATOMIC_ACQUIRE);
                    if (sched_thread_handed_off(leader)
                        || (lst != THREAD_BLOCKED && lst != THREAD_ZOMBIE)) {
                        still_active = 1;
                        if (sched_thread_owner_cpu(leader) != THREAD_CPU_NONE) {
                            send_ipi = 1;
                        }
                    }
                    continue;
                }
                ThreadState mst = __atomic_load_n(&member->state, __ATOMIC_ACQUIRE);
                if (mst < THREAD_ZOMBIE || sched_thread_handed_off(member)) {
                    still_active = 1;
                    if (sched_thread_owner_cpu(member) != THREAD_CPU_NONE) {
                        send_ipi = 1;
                    }
                } else if (member->address_space != NULL
                           && detach_count < 64U
                           && __atomic_load_n(&member->lifecycle_refs,
                                              __ATOMIC_RELAXED) < UINT16_MAX) {
                    __atomic_fetch_add(&member->lifecycle_refs, 1U, __ATOMIC_ACQ_REL);
                    detach_list[detach_count++] = member;
                    need_reap = 1;
                }
            }
        }
        spinlock_release(&g_sched_lock);
        spinlock_irq_restore(flags);

        for (uint32_t d = 0; d < detach_count; d++) {
            NevaThread* sib = detach_list[d];
            service_process_resources_released(sib);
            frame_grant_unmap_all(sib);
            sib->address_space = NULL;
            sched_thread_unpin_ref(sib);
        }

        if (aborted) {
            PagerRequestWaiter* abort_pw = NULL;
            ipc_flags = ipc_rendezvous_lock();
            (void)spinlock_acquire_irqsave(&g_sched_lock);
            leader->tg_exec_in_progress = 0U;
            if (leader->tg_exec_reviving) {
                leader->tg_exec_reviving = 0U;
                if (__atomic_load_n(&leader->state, __ATOMIC_ACQUIRE)
                    == THREAD_BLOCKED) {
                    abort_pw = sched_stop_thread_locked(leader, leader->exit_code);
                    need_reap = 1;
                }
            }
            spinlock_release(&g_sched_lock);
            ipc_rendezvous_unlock(ipc_flags);
            sched_finish_pager_wait_cancel(abort_pw);
            if (need_reap) sched_wake_kreaper();
            return -1;
        }
        if (!still_active && detach_count == 0U) break;
        if (send_ipi) irq_controller_send_reschedule();
        arch_memory_barrier_system();
    }

    if (need_reap) sched_wake_kreaper();
    return 0;
}

void scheduler_exec_finish_group(NevaThread* leader) {
    if (!leader) return;
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    leader->tg_exec_in_progress = 0U;
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
}

[[noreturn]] void scheduler_exec_handoff_to_leader(NevaThread* current,
                                                   NevaThread* leader) {
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    int killed = leader->tg_exiting != 0U;
    int exit_code = leader->exit_code;
    sched_reap_remove_locked(leader);
    leader->tg_leader_exited_early = 0U;
    leader->tg_exec_reviving = 0U;
    leader->tg_exec_in_progress = 0U;
    leader->tg_live_threads = 2U; // leader + current (exiting immediately)
    leader->resources_released = 0U;
    leader->reap_requested = 0U;
    int wake_cpu = -1;
    if (!killed) {
        leader->exit_code = 0;
        leader->exit_signal = 0U;
        spinlock_acquire(&leader->state_lock);
        sched_wait_reset_state_locked(leader);
        __atomic_store_n(&leader->running_cpu, THREAD_CPU_NONE, __ATOMIC_RELEASE);
        __atomic_store_n(&leader->state, THREAD_READY, __ATOMIC_RELEASE);
        uint64_t now_ns = (leader->priority == THREAD_PRIORITY_LOW)
            ? timekeeping_monotonic_ns() : 0ULL;
        sched_runq_enqueue_state_locked(leader, now_ns);
        wake_cpu = sched_pick_idle_cpu_for_thread(leader);
        spinlock_release(&leader->state_lock);
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);

    current->clear_tid_va = 0U;
    if (killed) {
        scheduler_kill_current(exit_code);
    }
    sched_wake_idle_cpu_if_needed(wake_cpu);
    scheduler_exit_current_thread(0);
}
