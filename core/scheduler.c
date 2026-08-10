//
// Created by cv2 on 27.03.2026.
//

#include "thread.h"
#include "debug.h"
#include "handle.h"
#include "mmu.h"
#include "cpulocal.h"
#include "spinlock.h"
#include "timekeeping.h"
#include "ipc_buffer.h"
#include "nameserver.h"
#include "shm.h"
#include "gic.h"

#include <stdint.h>

extern void kfree(void* ptr);

// Forward declaration — scheduler_idle is defined after scheduler_kill_current_with_code
extern void scheduler_idle(void);
[[noreturn]] extern void scheduler_enter_idle_stack(uint64_t sp);
[[noreturn]] extern void restore_context_and_eret(uint64_t sp);

#define MAX_THREADS 32

static NevaThread* threads[MAX_THREADS];
static int thread_count = 0;
static SpinLock g_sched_lock;
volatile int g_scheduler_active = 0;
static uint32_t next_pid = 10;

static void scheduler_reap_deferred(void);
static int thread_handed_off_locked(const NevaThread* thread);

uint32_t scheduler_alloc_pid(void) {
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    uint32_t pid = next_pid++;
    if (next_pid < 10) next_pid = 10;
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    return pid;
}

int scheduler_thread_count(void) {
    if (g_scheduler_active) scheduler_reap_deferred();
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    int count = 0;
    for (int i = 0; i < thread_count; i++) {
        if (threads[i]) count++;
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    return count;
}

static void switch_ttbr0(AddressSpace* as) {
    mmu_activate_address_space(as);
}

int scheduler_add_thread(NevaThread* thread) {
    if (!thread) return -1;
    if (g_scheduler_active) scheduler_reap_deferred();
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);

    // Find a free slot (NULL entry) or append
    int slot = -1;
    for (int i = 0; i < thread_count; i++) {
        if (threads[i] == NULL) {
            slot = i;
            break;
        }
    }
    if (slot == -1 && thread_count < MAX_THREADS) {
        slot = thread_count++;
    }

    int result = -1;
    if (slot >= 0) {
        thread->state = THREAD_READY;
        thread->running_cpu = THREAD_CPU_NONE;
        thread->lifecycle_refs = 0;
        thread->resources_released = 0;
        thread->reap_requested = 0;
        threads[slot] = thread;
        result = 0;
    } else {
        LOG_ERROR0("sched: no thread slots!\n");
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);

    // Wake any idle secondary CPUs so they can pick up the new thread
    if (result == 0) __asm__ volatile("sev" ::: "memory");
    return result;
}

NevaThread* scheduler_current_thread(void) {
    return cpulocal_current_thread();
}

// Check if a child PID belongs to the given parent and has exited.
// Returns: 1 = dead, 0 = alive, -1 = not found / not our child
// On dead, writes exit code to *out_exit_code.
int scheduler_is_child_dead(uint32_t parent_pid, uint32_t child_pid,
                            int* out_exit_code) {
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    int result = -1;
    for (int i = 0; i < thread_count; i++) {
        if (threads[i] == NULL) continue;
        if (threads[i]->id == child_pid) {
            if (threads[i]->parent_pid != parent_pid) {
                result = -1;
            } else if (threads[i]->state == THREAD_ZOMBIE
                       || threads[i]->state == THREAD_REAPABLE) {
                result = 1;
                if (out_exit_code) *out_exit_code = threads[i]->exit_code;
            } else {
                result = 0; // alive
            }
            break;
        }
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    return result;
}

// Find the highest-priority runnable thread, starting from `start` (inclusive).
// Only THREAD_READY threads are eligible; every other lifecycle state is skipped.
// Caller must hold g_sched_lock.
static int find_next_alive(int start) {
    int best = -1;
    ThreadPriority best_pri = THREAD_PRIORITY_COUNT;

    for (int i = 0; i < thread_count; i++) {
        int idx = (start + i) % thread_count;
        if (threads[idx] == NULL) continue;
        if (threads[idx]->state != THREAD_READY) continue;
        // A CPU may have published this thread as READY while it is still
        // unwinding scheduler_switch() on the thread's kernel stack. Do not
        // resume that stack elsewhere until the old CPU crosses its next
        // deferred-reaper safe point.
        if (thread_handed_off_locked(threads[idx])) continue;
        if (threads[idx]->priority < best_pri) {
            best_pri = threads[idx]->priority;
            best = idx;
        }
    }
    return best;
}

// Find a thread by PID and pin its lifecycle until scheduler_thread_release().
NevaThread* scheduler_find_by_pid(uint32_t pid) {
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    NevaThread* result = NULL;
    for (int i = 0; i < thread_count; i++) {
        if (threads[i] == NULL) continue;
        if (threads[i]->id == pid && threads[i]->state < THREAD_DYING
            && threads[i]->lifecycle_refs != UINT16_MAX) {
            result = threads[i];
            result->lifecycle_refs++;
            break;
        }
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    return result;
}

void scheduler_thread_release(NevaThread* thread) {
    if (!thread) return;
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    if (thread->lifecycle_refs > 0) thread->lifecycle_refs--;
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
}

// Unblock a thread — set it to READY so the scheduler picks it up.
void scheduler_unblock(NevaThread* t) {
    if (!t) return;
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    if (t->state == THREAD_BLOCKED) t->state = THREAD_READY;
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
}

// Get a lifecycle-pinned thread by index (for IPC scans).
NevaThread* scheduler_get_thread(int idx) {
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    NevaThread* result = NULL;
    if (idx >= 0 && idx < thread_count && threads[idx]
        && threads[idx]->state < THREAD_ZOMBIE
        && threads[idx]->lifecycle_refs != UINT16_MAX) {
        result = threads[idx];
        result->lifecycle_refs++;
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    return result;
}

// ============================================================================
// Timer Tick & Sleep Wakeup
// ============================================================================

void scheduler_tick(void) {
    uint64_t now = timekeeping_monotonic_ticks();
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);

    // Every CPU may check sleepers on its local scheduling tick. Deadlines are
    // system-wide counter values, so multiple timer IRQ streams cannot advance time.
    for (int i = 0; i < thread_count; i++) {
        if (threads[i] == NULL) continue;
        if (threads[i]->state == THREAD_BLOCKED
            && threads[i]->wakeup_time != 0
            && threads[i]->ipc_state == IPC_NONE
            && timekeeping_deadline_reached(now, threads[i]->wakeup_time)) {
            threads[i]->wakeup_time = 0;
            threads[i]->state = THREAD_READY;
        }
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
}

uint64_t scheduler_uptime_ms(void) {
    return timekeeping_uptime_ms();
}

uint64_t scheduler_uptime_ticks_get(void) {
    return timekeeping_uptime_ticks();
}

static int parent_alive_locked(const NevaThread* thread) {
    if (!thread || thread->parent_pid == 0) return 0;
    for (int i = 0; i < thread_count; i++) {
        if (threads[i] && threads[i]->id == thread->parent_pid
            && threads[i]->state < THREAD_ZOMBIE) {
            return 1;
        }
    }
    return 0;
}

// Complete outstanding calls when a server exits. Endpoint objects may remain
// reachable until registry/handle cleanup, but no caller may remain blocked on
// a scheduler identity that can no longer reply.
static void ipc_notify_peer_death_locked(uint32_t dead_pid) {
    for (int i = 0; i < thread_count; i++) {
        NevaThread* peer = threads[i];
        if (!peer || peer->id == dead_pid || peer->state >= THREAD_ZOMBIE) continue;

        if (peer->state == THREAD_BLOCKED && peer->ipc_state == IPC_CALLING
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
            peer->state = THREAD_READY;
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

            if (peer->state == THREAD_BLOCKED
                && peer->ipc_state == IPC_ASYNC_WAITING
                && (peer->ipc_wait_slot == 0xFF
                    || peer->ipc_wait_slot == (uint8_t)slot_index)) {
                ((TrapFrame*)peer->kernel_sp)->x[0] = (uint64_t)-1;
                slot->target_pid = 0;
                slot->completed = 0;
                if (peer->async_count > 0) peer->async_count--;
                peer->ipc_wait_slot = 0xFF;
                peer->ipc_state = IPC_NONE;
                peer->state = THREAD_READY;
            }
        }
    }
}

static void stop_thread_locked(NevaThread* thread, int exit_code) {
    if (!thread || thread->state >= THREAD_ZOMBIE) return;
    ipc_notify_peer_death_locked(thread->id);
    thread->exit_code = exit_code;
    thread->running_cpu = THREAD_CPU_NONE;
    thread->state = parent_alive_locked(thread) ? THREAD_ZOMBIE : THREAD_REAPABLE;
    thread->reap_requested = thread->state == THREAD_REAPABLE;

    // A dying parent can no longer wait. Detach living children and make
    // already-stopped children immediately reapable.
    for (int i = 0; i < thread_count; i++) {
        NevaThread* child = threads[i];
        if (!child || child->parent_pid != thread->id) continue;
        child->parent_pid = 0;
        if (child->state == THREAD_ZOMBIE) {
            child->state = THREAD_REAPABLE;
            child->reap_requested = 1;
        }
    }
}

static int thread_handed_off_locked(const NevaThread* thread) {
    for (uint32_t cpu = 0; cpu < g_cpu_count; cpu++) {
        if (g_cpu_locals[cpu].current_thread == thread
            || g_cpu_locals[cpu].retired_thread == thread) {
            return 1;
        }
    }
    return 0;
}

static int release_thread_resources(NevaThread* thread) {
    if (!thread || thread->resources_released) return 0;

    // External mappings must be released while their address space still
    // exists. Neither path depends on a live capability handle.
    ns_unregister_owner(thread->id);
    shm_unmap_all(thread);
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
    return 0;
}

static void scheduler_reap_deferred(void) {
    CpuLocal* cpu = cpulocal_get();

    for (;;) {
        uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
        // Crossing into the reaper on this CPU proves its prior exception
        // stack has been abandoned. Synchronize the handoff with other CPUs'
        // thread_handed_off_locked() scans under the same lock.
        if (cpu) cpu->retired_thread = NULL;
        NevaThread* candidate = NULL;
        int needs_resource_release = 0;
        for (int i = 0; i < thread_count; i++) {
            NevaThread* thread = threads[i];
            if (!thread || thread->state < THREAD_ZOMBIE
                || thread->lifecycle_refs != 0
                || thread_handed_off_locked(thread)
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
        if (!candidate) return;

        if (needs_resource_release && release_thread_resources(candidate) < 0) {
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
        if (candidate->state == THREAD_REAPABLE
            && candidate->lifecycle_refs == 0
            && !thread_handed_off_locked(candidate)) {
            for (int i = 0; i < thread_count; i++) {
                if (threads[i] == candidate) {
                    threads[i] = NULL;
                    free_thread = 1;
                    break;
                }
            }
        }
        spinlock_release(&g_sched_lock);
        spinlock_irq_restore(flags);

        if (free_thread) {
            extern void kfree_thread_owned(NevaThread* owner);
            kfree_thread_owned(candidate);
        }
    }
}

int scheduler_request_kill(uint32_t pid, int exit_code) {
    // IPC state always nests outside scheduler state. This prevents teardown
    // from racing a call/reply transition without introducing a lock-order
    // inversion with IPC paths that lifecycle-pin or unblock threads.
    uint64_t ipc_flags = ipc_rendezvous_lock();
    (void)spinlock_acquire_irqsave(&g_sched_lock);
    int result = -1;
    for (int i = 0; i < thread_count; i++) {
        NevaThread* target = threads[i];
        if (!target || target->id != pid || target->state >= THREAD_DYING) continue;
        if (target->state == THREAD_RUNNING) {
            target->state = THREAD_DYING;
            target->exit_code = exit_code;
        } else {
            stop_thread_locked(target, exit_code);
        }
        result = 0;
        break;
    }
    spinlock_release(&g_sched_lock);
    ipc_rendezvous_unlock(ipc_flags);
    if (result == 0) {
        gic_send_reschedule();
        __asm__ volatile("sev" ::: "memory");
    }
    return result;
}

static void fp_state_save(NevaThread* thread) {
    uint64_t* fp = thread->fp_regs;
    __asm__ volatile(
        "stp q0, q1, [%0, #0]\n"
        "stp q2, q3, [%0, #32]\n"
        "stp q4, q5, [%0, #64]\n"
        "stp q6, q7, [%0, #96]\n"
        "stp q8, q9, [%0, #128]\n"
        "stp q10, q11, [%0, #160]\n"
        "stp q12, q13, [%0, #192]\n"
        "stp q14, q15, [%0, #224]\n"
        "stp q16, q17, [%0, #256]\n"
        "stp q18, q19, [%0, #288]\n"
        "stp q20, q21, [%0, #320]\n"
        "stp q22, q23, [%0, #352]\n"
        "stp q24, q25, [%0, #384]\n"
        "stp q26, q27, [%0, #416]\n"
        "stp q28, q29, [%0, #448]\n"
        "stp q30, q31, [%0, #480]\n"
        : : "r"(fp) : "memory"
    );
}

static void fp_state_restore(const NevaThread* thread) {
    const uint64_t* fp = thread->fp_regs;
    __asm__ volatile(
        "ldp q0, q1, [%0, #0]\n"
        "ldp q2, q3, [%0, #32]\n"
        "ldp q4, q5, [%0, #64]\n"
        "ldp q6, q7, [%0, #96]\n"
        "ldp q8, q9, [%0, #128]\n"
        "ldp q10, q11, [%0, #160]\n"
        "ldp q12, q13, [%0, #192]\n"
        "ldp q14, q15, [%0, #224]\n"
        "ldp q16, q17, [%0, #256]\n"
        "ldp q18, q19, [%0, #288]\n"
        "ldp q20, q21, [%0, #320]\n"
        "ldp q22, q23, [%0, #352]\n"
        "ldp q24, q25, [%0, #384]\n"
        "ldp q26, q27, [%0, #416]\n"
        "ldp q28, q29, [%0, #448]\n"
        "ldp q30, q31, [%0, #480]\n"
        : : "r"(fp) : "memory"
    );
}

// This is called by the Trap Handler and IRQ Handler!
uint64_t scheduler_switch(uint64_t current_sp) {
    scheduler_reap_deferred();
    uint64_t ipc_flags = ipc_rendezvous_lock();
    (void)spinlock_acquire_irqsave(&g_sched_lock);

    if (thread_count == 0) {
        spinlock_release(&g_sched_lock);
        ipc_rendezvous_unlock(ipc_flags);
        return current_sp;
    }

    CpuLocal* cl = cpulocal_get();

    NevaThread* previous = cl->current_thread;
    // Save the current stack pointer into the suspended thread.
    if (previous) {
        previous->kernel_sp = current_sp;
        // Protect every outgoing kernel stack, not only dead ones. The old CPU
        // remains on this stack until the assembly trap epilogue installs the
        // selected thread's SP.
        cl->retired_thread = previous;
        // Only demote to READY if still RUNNING (not killed during this quantum)
        if (previous->state == THREAD_RUNNING) {
            previous->state = THREAD_READY;
            previous->running_cpu = THREAD_CPU_NONE;
        } else if (previous->state == THREAD_DYING) {
            stop_thread_locked(previous, previous->exit_code);
        } else {
            previous->running_cpu = THREAD_CPU_NONE;
        }

        fp_state_save(previous);
    }

    // Find the highest-priority alive thread (round-robin)
    // Start from after current thread if possible, otherwise from 0
    int start = 0;
    if (previous) {
        // Find current thread's index for round-robin
        for (int i = 0; i < thread_count; i++) {
            if (threads[i] == previous) {
                start = (i + 1) % thread_count;
                break;
            }
        }
    }

    int next = find_next_alive(start);
    if (next == -1) {
        uint64_t idle_sp = cl->idle_sp;
        cl->current_thread = NULL;
        switch_ttbr0(NULL);
        spinlock_release(&g_sched_lock);
        ipc_rendezvous_release();
        // Keep IRQs masked until scheduler_enter_idle_stack installs the
        // durable per-CPU idle stack.
        scheduler_enter_idle_stack(idle_sp);
    }

    cl->current_thread = threads[next];
    cl->current_thread->state = THREAD_RUNNING;
    cl->current_thread->running_cpu = cl->cpu_id;

    // Switch TTBR0 if the new thread has its own address space
    switch_ttbr0(cl->current_thread->address_space);

    fp_state_restore(cl->current_thread);

    spinlock_release(&g_sched_lock);
    ipc_rendezvous_release();
    // Keep IRQs masked until the assembly epilogue installs the selected
    // kernel stack and eret restores that thread's saved PSTATE.

    // Return the new stack pointer
    return cl->current_thread->kernel_sp;
}
int scheduler_reap_child(uint32_t parent_pid, uint32_t child_pid) {
    // Release stopped-thread resources before reporting wait completion. A
    // ZOMBIE remains published until its parent has collected the status, so
    // the deferred reaper can safely tear it down without losing that status.
    scheduler_reap_deferred();

    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    int result = -1;
    NevaThread* free_thread = NULL;
    for (int i = 0; i < thread_count; i++) {
        NevaThread* child = threads[i];
        if (!child || child->id != child_pid || child->parent_pid != parent_pid
            || (child->state != THREAD_ZOMBIE
                && child->state != THREAD_REAPABLE)) {
            continue;
        }

        if (!child->resources_released || child->lifecycle_refs != 0
            || thread_handed_off_locked(child)) {
            // The caller must yield and retry. Keeping the child as a zombie
            // preserves its exit status while another CPU crosses a safe
            // reaper point.
            result = 1;
            break;
        }

        child->state = THREAD_REAPABLE;
        child->reap_requested = 1;
        threads[i] = NULL;
        free_thread = child;
        result = 0;
        break;
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);

    if (free_thread) {
        extern void kfree_thread_owned(NevaThread* owner);
        kfree_thread_owned(free_thread);
    } else if (result == 1) {
        __asm__ volatile("sev" ::: "memory");
    }
    return result;
}

[[noreturn]] void scheduler_kill_current(int exit_code) {
    (void)ipc_rendezvous_lock();
    (void)spinlock_acquire_irqsave(&g_sched_lock);
    CpuLocal* cl = cpulocal_get();
    NevaThread* dead = cl->current_thread;
    int start = 0;
    if (dead) {
        dead->exit_code = exit_code;
        for (int i = 0; i < thread_count; i++) {
            if (threads[i] == dead) {
                start = (i + 1) % thread_count;
                break;
            }
        }
        stop_thread_locked(dead, exit_code);
        // The reaper must not release this stack until the CPU has resumed on
        // a different thread or its durable idle stack.
        cl->retired_thread = dead;
    }

    int next = find_next_alive(start);
    uint64_t target_sp = 0;
    uint64_t idle_sp = cl->idle_sp;
    if (next >= 0) {
        cl->current_thread = threads[next];
        cl->current_thread->state = THREAD_RUNNING;
        cl->current_thread->running_cpu = cl->cpu_id;
        switch_ttbr0(cl->current_thread->address_space);
        fp_state_restore(cl->current_thread);
        target_sp = cl->current_thread->kernel_sp;
    } else {
        cl->current_thread = NULL;
        switch_ttbr0(NULL);
    }
    spinlock_release(&g_sched_lock);
    ipc_rendezvous_release();
    // Keep IRQs masked across both stack handoff paths. eret restores the
    // selected thread's PSTATE; the idle trampoline unmasks after switching
    // to the durable per-CPU stack.

    if (target_sp != 0) {
        restore_context_and_eret(target_sp);
    }
    scheduler_enter_idle_stack(idle_sp);
}

void scheduler_start(void) {
    spinlock_init(&g_sched_lock);
    g_scheduler_active = 1;
    __asm__ volatile("sev" ::: "memory");

    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);

    if (thread_count > 0) {
        // Start the highest-priority thread (not just index 0)
        int idx = find_next_alive(0);
        if (idx == -1) {
            spinlock_release(&g_sched_lock);
            spinlock_irq_restore(flags);
            LOG_ERROR0("PANIC: No alive threads to start.\n");
            while (1) __asm__ volatile("wfe");
        }

        CpuLocal* cl = cpulocal_get();

        // Save the idle stack pointer so scheduler_switch() can return here
        // when all threads are blocked/dead (mirrors scheduler_idle()).
        uint64_t idle_sp;
        __asm__ volatile("mov %0, sp" : "=r"(idle_sp));
        cl->idle_sp = idle_sp;

        cl->current_thread = threads[idx];
        cl->current_thread->state = THREAD_RUNNING;
        cl->current_thread->running_cpu = cl->cpu_id;

        // Switch TTBR0 if the first thread has its own address space
        switch_ttbr0(cl->current_thread->address_space);
        fp_state_restore(cl->current_thread);

        spinlock_release(&g_sched_lock);
        // NOTE: do NOT restore IRQs here. Keep DAIF.I set so the timer
        // can't preempt us between this point and the eret. The eret to
        // EL0 with SPSR=0x340 will unmask IRQs at EL0.

        // Kick off the very first thread by forging a return from trap!
        restore_context_and_eret(cl->current_thread->kernel_sp);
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
        __asm__ volatile("wfe" ::: "memory");
    }

    // Keep one stable resume point per CPU. scheduler_enter_idle_stack()
    // re-enters this function, so replacing idle_sp on every entry would walk
    // the boot stack downward until timer IRQ frames corrupt adjacent memory.
    if (cl->idle_sp == 0) {
        uint64_t idle_sp;
        __asm__ volatile("mov %0, sp" : "=r"(idle_sp));
        cl->idle_sp = idle_sp;
    }

    while (1) {
        scheduler_reap_deferred();
        // Check if there's a runnable thread
        uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
        if (thread_count > 0) {
            int next = find_next_alive(0);
            if (next != -1) {
                cl->current_thread = threads[next];
                cl->current_thread->state = THREAD_RUNNING;
                cl->current_thread->running_cpu = cl->cpu_id;

                switch_ttbr0(cl->current_thread->address_space);
                fp_state_restore(cl->current_thread);
                uint64_t target_sp = cl->current_thread->kernel_sp;
                spinlock_release(&g_sched_lock);

                // Jump into the thread (doesn't return while thread runs;
                // scheduler_switch re-enters us on the stable idle stack).
                // Keep IRQs masked until eret restores the thread's PSTATE.
                restore_context_and_eret(target_sp);
            }
        }
        spinlock_release(&g_sched_lock);
        spinlock_irq_restore(flags);

        // No runnable threads — wait for wake
        __asm__ volatile("wfe" ::: "memory");
    }
}
