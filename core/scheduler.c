//
// Created by cv2 on 27.03.2026.
//

#include "thread.h"
#include "console.h"
#include "debug.h"
#include "handle.h"
#include "mmu.h"
#include "pmm.h"
#include "cpulocal.h"
#include "spinlock.h"

#include <stdint.h>

extern IConsole* g_console;
extern void kfree(void* ptr);

// Forward declaration — scheduler_idle is defined after scheduler_kill_current_with_code
extern void scheduler_idle(void);

#define MAX_THREADS 32

static NevaThread* threads[MAX_THREADS];
static int thread_count = 0;
static SpinLock g_sched_lock;
volatile int g_scheduler_active = 0;
static uint32_t next_pid = 10;

uint32_t scheduler_alloc_pid(void) {
    return next_pid++;
}

int scheduler_thread_count(void) {
    int count = 0;
    for (int i = 0; i < thread_count; i++) {
        if (threads[i]) count++;
    }
    return count;
}

static void switch_ttbr0(AddressSpace* as) {
    // Kernel threads (no address_space) use the kernel's PGD
    if (!as) as = mmu_kernel_address_space();
    uint64_t ttbr0 = ((uint64_t)as->asid << 48) | (uintptr_t)as->pgd;
    __asm__ volatile("msr ttbr0_el1, %0" : : "r"(ttbr0) : "memory");
}

void scheduler_add_thread(NevaThread* thread) {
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

    if (slot >= 0) {
        thread->state = THREAD_READY;
        threads[slot] = thread;
    } else {
        LOG_ERROR0("sched: no thread slots!\n");
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);

    // Wake any idle secondary CPUs so they can pick up the new thread
    __asm__ volatile("sev" ::: "memory");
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
            } else if (threads[i]->state == THREAD_DEAD) {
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
// Only THREAD_READY threads are eligible (BLOCKED and DEAD are skipped).
// Caller must hold g_sched_lock.
static int find_next_alive(int start) {
    int best = -1;
    ThreadPriority best_pri = THREAD_PRIORITY_COUNT;

    for (int i = 0; i < thread_count; i++) {
        int idx = (start + i) % thread_count;
        if (threads[idx] == NULL) continue;
        if (threads[idx]->state != THREAD_READY) continue;
        if (threads[idx]->priority < best_pri) {
            best_pri = threads[idx]->priority;
            best = idx;
        }
    }
    return best;
}

// Find a thread by its PID. Returns the thread pointer or NULL.
NevaThread* scheduler_find_by_pid(uint32_t pid) {
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    NevaThread* result = NULL;
    for (int i = 0; i < thread_count; i++) {
        if (threads[i] == NULL) continue;
        if (threads[i]->id == pid && threads[i]->state != THREAD_DEAD) {
            result = threads[i];
            break;
        }
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    return result;
}

// Unblock a thread — set it to READY so the scheduler picks it up.
void scheduler_unblock(NevaThread* t) {
    if (t && t->state == THREAD_BLOCKED) {
        t->state = THREAD_READY;
    }
}

// Get thread by index (for IPC scan). Returns NULL if out of range.
NevaThread* scheduler_get_thread(int idx) {
    if (idx < 0 || idx >= thread_count) return NULL;
    return threads[idx];
}

// ============================================================================
// Timer Tick & Sleep Wakeup
// ============================================================================

static uint64_t system_uptime_ticks = 0;

void scheduler_tick(void) {
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    system_uptime_ticks++;

    // Check sleeping threads
    for (int i = 0; i < thread_count; i++) {
        if (threads[i] == NULL) continue;
        if (threads[i]->state == THREAD_BLOCKED
            && threads[i]->wakeup_time != 0
            && threads[i]->ipc_state == IPC_NONE
            && threads[i]->wakeup_time <= system_uptime_ticks) {
            threads[i]->wakeup_time = 0;
            scheduler_unblock(threads[i]);
        }
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
}

uint64_t scheduler_uptime_ms(void) {
    extern uint64_t timer_get_frequency(void);
    uint64_t freq = timer_get_frequency();
    if (freq == 0) return 0;
    return system_uptime_ticks / (freq / 1000);
}

uint64_t scheduler_uptime_ticks_get(void) {
    return system_uptime_ticks;
}

// This is called by the Trap Handler and IRQ Handler!
uint64_t scheduler_switch(uint64_t current_sp) {
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);

    if (thread_count == 0) {
        spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
        return current_sp;
    }

    CpuLocal* cl = cpulocal_get();

    // Save the current stack pointer into the suspended thread
    if (cl->current_thread) {
        cl->current_thread->kernel_sp = current_sp;
        // Only demote to READY if still RUNNING (not killed during this quantum)
        if (cl->current_thread->state == THREAD_RUNNING) {
            cl->current_thread->state = THREAD_READY;
        }

        // Save FP/NEON registers (Q0-Q31) to current thread
        uint64_t* fp = cl->current_thread->fp_regs;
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

    // Find the highest-priority alive thread (round-robin)
    // Start from after current thread if possible, otherwise from 0
    int start = 0;
    if (cl->current_thread) {
        // Find current thread's index for round-robin
        for (int i = 0; i < thread_count; i++) {
            if (threads[i] == cl->current_thread) {
                start = (i + 1) % thread_count;
                break;
            }
        }
    }

    int next = find_next_alive(start);
    if (next == -1) {
        // No runnable threads — return the saved TrapFrame so the
        // IRQ handler restores it and resumes the idle loop (or the
        // just-demoted current thread on a spin-wait path).
        // NOTE: must NOT return cl->idle_sp here — that is a raw C
        // stack pointer, not a TrapFrame.  restore_context would read
        // garbage and eret would crash the CPU.
        spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
        cl->current_thread = NULL;
        return current_sp;
    }

    cl->current_thread = threads[next];
    cl->current_thread->state = THREAD_RUNNING;

    // Switch TTBR0 if the new thread has its own address space
    switch_ttbr0(cl->current_thread->address_space);

    // Restore FP/NEON registers (Q0-Q31) from new thread
    {
        uint64_t* fp = cl->current_thread->fp_regs;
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

    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);

    // Return the new stack pointer
    return cl->current_thread->kernel_sp;
}

// Reap all zombie children of a dying parent thread.
// Called while g_sched_lock is held. Collects zombie pointers into `reap_list`
// and nullifies their slots. Caller must free them after releasing the lock.
// Returns the number of zombies collected.
static int reap_orphaned_zombies(uint32_t dead_pid, NevaThread** reap_list, int max_reap) {
    int count = 0;
    for (int i = 0; i < thread_count && count < max_reap; i++) {
        if (threads[i] && threads[i]->parent_pid == dead_pid
            && threads[i]->state == THREAD_DEAD) {
            reap_list[count++] = threads[i];
            threads[i] = NULL;
        }
    }
    return count;
}

// Free a list of zombie threads (call AFTER releasing g_sched_lock).
static void free_zombie_list(NevaThread** list, int count) {
    extern void kfree_thread_owned(NevaThread* owner);
    for (int i = 0; i < count; i++) {
        // Free address space, handles, IPC buffers if not already done
        if (list[i]->handles) {
            process_handle_release_all(list[i]);
        }
        if (list[i]->ipc_buf_paddr) {
            pmm_free_page(list[i]->ipc_buf_paddr);
        }
        for (int s = 0; s < IPC_ASYNC_SLOTS; s++) {
            if (list[i]->async_slots[s].buf_paddr) {
                pmm_free_page(list[i]->async_slots[s].buf_paddr);
            }
        }
        kfree_thread_owned(list[i]);
    }
}

// Kill the current thread and switch to the next alive one.
// Called when a thread exits or faults. Never returns.
// Reap a zombie child: set slot to NULL and free thread struct + stack.
// Returns 0 on success, -1 if child not found or not dead.
// Caller must NOT hold g_sched_lock.
int scheduler_reap_child(uint32_t parent_pid, uint32_t child_pid) {
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);

    for (int i = 0; i < thread_count; i++) {
        if (threads[i] == NULL) continue;
        if (threads[i]->id == child_pid) {
            if (threads[i]->parent_pid != parent_pid) break;
            if (threads[i]->state != THREAD_DEAD) break;

            // Found our dead child — reclaim the slot AND free memory
            // while still holding g_sched_lock.  This prevents the freed
            // slot from being reused by another CPU before the zombie's
            // memory is actually reclaimed (which would let kfree_thread_owned
            // walk a corrupted owned_allocs list or free pages the new
            // thread already uses).
            NevaThread* zombie = threads[i];
            threads[i] = NULL;

            // Free thread struct and kernel stack under the sched lock.
            // Lock ordering: g_sched_lock → g_heap_lock (via kfree) is safe
            // because no code path acquires g_heap_lock first then g_sched_lock.
            extern void kfree_thread_owned(NevaThread* owner);
            kfree_thread_owned(zombie);

            spinlock_release(&g_sched_lock);
            spinlock_irq_restore(flags);
            return 0;
        }
    }

    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    return -1;
}

[[noreturn]] void scheduler_kill_current(int exit_code) {
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);

    // Save resource pointers from the dying thread before we touch anything.
    NevaThread* dead = NULL;
    AddressSpace* dead_as = NULL;

    CpuLocal* cl = cpulocal_get();

    if (cl->current_thread) {
        dead = cl->current_thread;
        dead->state = THREAD_DEAD;
        dead->exit_code = exit_code;
        dead_as = dead->address_space;
        dead->address_space = NULL;
        dead->k_stack = NULL;
    }

    // Find the next alive thread FIRST — before destroying any page tables.
    int start = 0;
    int dead_slot = -1;
    if (dead) {
        for (int i = 0; i < thread_count; i++) {
            if (threads[i] == dead) {
                start = (i + 1) % thread_count;
                dead_slot = i;
                break;
            }
        }
    }

    int next = find_next_alive(start);

    if (next == -1) {
        // No runnable threads on this CPU.  On SMP this is normal when all
        // other threads are RUNNING on other CPUs.  Transition this CPU to
        // idle instead of panicking.
        cl->current_thread = NULL;

        // Leave the dead thread as a zombie in its slot.  The parent
        // will reap it via sys_wait.  For orphans (no parent), we accept
        // a small memory leak rather than trying to free the kernel stack
        // we are currently running on.

        // Reap any orphaned zombie children so their slots don't leak.
        NevaThread* orphan_reap[MAX_THREADS];
        int orphan_count = 0;
        if (dead) {
            orphan_count = reap_orphaned_zombies(dead->id, orphan_reap, MAX_THREADS);
        }

        switch_ttbr0(NULL);
        spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);

        // Free orphaned zombies now that sched lock is released
        if (orphan_count > 0) {
            free_zombie_list(orphan_reap, orphan_count);
        }

        // Free expensive resources (address space, handles, IPC buffers)
        // but NOT the thread struct / kernel stack (still in use).
        if (dead_as) {
            mmu_destroy_user_mapping(dead_as);
            mmu_destroy_address_space(dead_as);
            kfree(dead_as);
        }
        if (dead && dead->handles) {
            process_handle_release_all(dead);
        }
        if (dead && dead->ipc_buf_paddr) {
            pmm_free_page(dead->ipc_buf_paddr);
        }
        if (dead) {
            for (int s = 0; s < IPC_ASYNC_SLOTS; s++) {
                if (dead->async_slots[s].buf_paddr) {
                    pmm_free_page(dead->async_slots[s].buf_paddr);
                }
            }
            // Clean up SHM mappings
            for (int i = 0; i < SHM_MAX_MAPPINGS; i++) {
                if (dead->shm_mappings[i].handle != 0) {
                    shm_unmap(dead, dead->shm_mappings[i].handle);
                }
            }
        }

        // Enter the idle loop — scheduler_idle will save its own idle_sp
        // and pick up threads when they become runnable on this CPU.
        // NOTE: we're on the dead thread's kernel stack, which is safe
        // because kfree only marks headers free (data survives).  Once
        // scheduler_idle picks a thread via restore_context_and_eret,
        // this stack is no longer in use.
        scheduler_idle();

        // Should never reach here
        while (1) __asm__ volatile("wfe");
    }

    cl->current_thread = threads[next];
    cl->current_thread->state = THREAD_RUNNING;

    // Switch TTBR0 to the new thread's page tables BEFORE destroying the
    // old ones.  Without this, mmu_destroy_user_mapping() invalidates the
    // TLB while TTBR0 still points at the dead thread's PGD — whose page-
    // table pages are about to be freed.  The next instruction fetch would
    // fault and the exception handler can't translate either → hang.
    switch_ttbr0(cl->current_thread->address_space);

    // Check if the parent is still alive to reap us via sys_wait.
    // If no parent (kernel-spawned) or parent already dead, clean up immediately.
    int has_living_parent = 0;
    if (dead && dead->parent_pid != 0) {
        for (int i = 0; i < thread_count; i++) {
            if (threads[i] && threads[i]->id == dead->parent_pid
                && threads[i]->state != THREAD_DEAD) {
                has_living_parent = 1;
                break;
            }
        }
    }

    int free_immediately = !has_living_parent;
    if (free_immediately && dead_slot >= 0) {
        // Orphan — no one will reap us, reclaim the slot now
        threads[dead_slot] = NULL;
    }
    // else: leave as zombie (THREAD_DEAD) in slot for sys_wait

    // Reap any orphaned zombie children so their slots don't leak
    NevaThread* orphan_reap[MAX_THREADS];
    int orphan_count = 0;
    if (dead) {
        orphan_count = reap_orphaned_zombies(dead->id, orphan_reap, MAX_THREADS);
    }

    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);

    // Free orphaned zombies now that sched lock is released
    if (orphan_count > 0) {
        free_zombie_list(orphan_reap, orphan_count);
    }

    // Now safe to tear down the dead thread's user mapping and address space.
    if (dead_as) {
        mmu_destroy_user_mapping(dead_as);
        mmu_destroy_address_space(dead_as);
        kfree(dead_as);  // Free the AddressSpace struct itself
    }
    if (dead && dead->handles) {
        process_handle_release_all(dead);
    }

    // Free any held IPC buffer page to prevent leaks
    if (dead && dead->ipc_buf_paddr) {
        pmm_free_page(dead->ipc_buf_paddr);
    }

    // Free any pending async slot buffers
    if (dead) {
        for (int s = 0; s < IPC_ASYNC_SLOTS; s++) {
            if (dead->async_slots[s].buf_paddr) {
                pmm_free_page(dead->async_slots[s].buf_paddr);
            }
        }
        // Clean up SHM mappings
        for (int i = 0; i < SHM_MAX_MAPPINGS; i++) {
            if (dead->shm_mappings[i].handle != 0) {
                shm_unmap(dead, dead->shm_mappings[i].handle);
            }
        }
    }

    // Free thread struct + kernel stack only if we're not leaving a zombie.
    // kfree() only marks the block header as free — it does NOT overwrite
    // the block data, so our stack frame survives long enough for the few
    // instructions between here and restore_context_and_eret.
    if (dead && free_immediately) {
        extern void kfree_thread_owned(NevaThread* owner);
        kfree_thread_owned(dead);
    }

    // Capture the target stack pointer while our stack is still valid.
    uint64_t target_sp = cl->current_thread->kernel_sp;

    // Jump to the next thread (never returns)
    extern void restore_context_and_eret(uint64_t sp);
    restore_context_and_eret(target_sp);

    // Should never reach here
    while (1);
}

// We will write this in Assembly
extern void restore_context_and_eret(uint64_t sp);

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

        // Switch TTBR0 if the first thread has its own address space
        switch_ttbr0(cl->current_thread->address_space);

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

    // Save our idle stack pointer so scheduler_switch can return here
    // when there are no runnable threads.
    uint64_t idle_sp;
    __asm__ volatile("mov %0, sp" : "=r"(idle_sp));
    cl->idle_sp = idle_sp;

    while (1) {
        // Check if there's a runnable thread
        uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
        if (thread_count > 0) {
            int next = find_next_alive(0);
            if (next != -1) {
                cl->current_thread = threads[next];
                cl->current_thread->state = THREAD_RUNNING;

                switch_ttbr0(cl->current_thread->address_space);
                uint64_t target_sp = cl->current_thread->kernel_sp;
                spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);

                // Jump into the thread (doesn't return while thread runs;
                // scheduler_switch may return us to idle later)
                restore_context_and_eret(target_sp);

                // We get back here when scheduler_switch returns idle_sp
                // (all threads are blocked/dead or running on other CPUs).
                // Re-save SP since it may have changed after eret.
                __asm__ volatile("mov %0, sp" : "=r"(idle_sp));
                cl->idle_sp = idle_sp;
                continue;
            }
        }
        spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);

        // No runnable threads — wait for wake
        __asm__ volatile("wfe" ::: "memory");
    }
}
