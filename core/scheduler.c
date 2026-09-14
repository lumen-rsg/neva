//
// Created by cv2 on 27.03.2026.
//

#include "thread.h"
#include "signal_runtime.h"
#include "debug.h"
#include "handle.h"
#include "mmu.h"
#include "cpulocal.h"
#include "spinlock.h"
#include "timekeeping.h"
#include "ipc_buffer.h"
#include "shm.h"
#include "frame_grant.h"
#include "pager_request.h"
#include "pager_dependency.h"
#include "pager_wait.h"
#include "gic.h"
#include "event.h"
#include "service_runtime.h"
#include "device_resource.h"
#include "audit_metrics.h"

#include <stdint.h>

extern void kfree(void* ptr);

// Forward declaration — scheduler_idle is defined after scheduler_kill_current_with_code
extern void scheduler_idle(void);
[[noreturn]] extern void scheduler_enter_idle_stack(uint64_t sp);
[[noreturn]] extern void restore_context_and_eret(uint64_t sp);

#define MAX_THREADS NEVA_MAX_THREADS

static NevaThread* threads[MAX_THREADS];
static int thread_count = 0;
static uint32_t reserved_thread_slots = 0;
static SpinLock g_sched_lock;
volatile int g_scheduler_active = 0;
static uint32_t next_pid = 10;
static uint64_t next_wait_sequence = 1;
static NevaThread* deadline_wait_head;
static NevaThread* deadline_wait_tail;

uint64_t scheduler_signal_state_lock(void) {
    return spinlock_acquire_irqsave(&g_sched_lock);
}

void scheduler_signal_state_unlock(uint64_t flags) {
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
}

static void scheduler_reap_deferred(void);
static int thread_handed_off_locked(const NevaThread* thread);
static void wait_reset_locked(NevaThread* thread);
static void deadline_enqueue_locked(NevaThread* thread);
static void deadline_unlink_locked(NevaThread* thread);
static void event_unlink_waiter_locked(NevaEvent* event, NevaThread* thread);
static PagerRequestWaiter* wait_cancel_locked(NevaThread* thread,
                                              NevaStatus status,
                                              int make_runnable);

typedef struct {
    NevaThread* parent;
    NevaThread* child;
} DeferredWaitCompletion;

static void complete_parent_wait_locked(NevaThread* child,
                                        DeferredWaitCompletion* completion);
static int parent_alive_locked(const NevaThread* thread);
static NevaStatus apply_job_signal_locked(NevaThread* thread, int signal_number,
                                          int capacity_checked, int* changed_out);

static void notify_sigchld_locked(NevaThread* child) {
    for (int index = 0; index < thread_count; index++) {
        NevaThread* parent = threads[index];
        if (!parent || parent->id != child->parent_pid
            || parent->state >= THREAD_DYING) continue;
        if (parent->signals.handlers[SIGCHLD] == SIG_IGN) return;
        parent->signals.pending |= 1U << SIGCHLD;
        if ((parent->signals.blocked & (1U << SIGCHLD)) == 0
            && !parent->signals.in_signal
            && parent->signals.handlers[SIGCHLD] != SIG_DFL
            && (parent->wait.reason == BLOCK_REASON_SIGNAL
                || parent->wait.reason == BLOCK_REASON_EVENT)) {
            (void)wait_cancel_locked(parent, NEVA_STATUS_INTERRUPTED, 1);
        }
        return;
    }
}

static void make_runnable_locked(NevaThread* thread) {
    if (!thread) return;
    if (thread->state == THREAD_STOPPED) {
        thread->stop_resume_state = THREAD_READY;
    } else if (thread->state == THREAD_BLOCKED) {
        thread->state = THREAD_READY;
    }
}

static void mark_blocked_locked(NevaThread* thread) {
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

static int scheduler_add_thread_locked(NevaThread* thread,
                                       int start_suspended) {
    int live_count = 0;
    for (int i = 0; i < thread_count; i++) {
        if (threads[i]) live_count++;
    }
    if ((uint32_t)live_count + reserved_thread_slots >= MAX_THREADS) return -1;

    // Find a free slot (NULL entry) or append
    int slot = -1;
    for (int i = 0; i < thread_count; i++) {
        if (threads[i] == NULL) {
            slot = i;
            break;
        }
    }
    if (slot == -1 && thread_count < MAX_THREADS) slot = thread_count++;
    if (slot < 0) return -1;

    thread->state = start_suspended ? THREAD_BLOCKED : THREAD_READY;
    thread->running_cpu = THREAD_CPU_NONE;
    thread->lifecycle_refs = 0;
    thread->resources_released = 0;
    thread->reap_requested = 0;
    thread->wait_sequence = 0;
    wait_reset_locked(thread);
    threads[slot] = thread;
    return 0;
}

int scheduler_add_thread(NevaThread* thread) {
    return scheduler_add_thread_mode(thread, 0);
}

int scheduler_add_thread_mode(NevaThread* thread, int start_suspended) {
    if (!thread) return -1;
    if (g_scheduler_active) scheduler_reap_deferred();
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    int result = scheduler_add_thread_locked(thread, start_suspended);
    if (result < 0) LOG_ERROR0("sched: no thread slots!\n");
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);

    // Wake any idle secondary CPUs so they can pick up the new thread
    if (result == 0 && !start_suspended) __asm__ volatile("sev" ::: "memory");
    return result;
}

int scheduler_reserve_thread(void) {
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    int live_count = 0;
    for (int i = 0; i < thread_count; i++) {
        if (threads[i]) live_count++;
    }
    int result = -1;
    if ((uint32_t)live_count + reserved_thread_slots < MAX_THREADS) {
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
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    if (result == 0 && !start_suspended) __asm__ volatile("sev" ::: "memory");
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
    if (g_scheduler_active) scheduler_reap_deferred();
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

NevaStatus scheduler_thread_acquire(NevaThread* thread) {
    if (!thread) return NEVA_STATUS_INVALID_ARGUMENT;
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    NevaStatus status = NEVA_STATUS_NOT_FOUND;
    for (int i = 0; i < thread_count; i++) {
        if (threads[i] != thread) continue;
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

static void wait_reset_locked(NevaThread* thread) {
    thread->wait.reason = BLOCK_REASON_NONE;
    thread->wait.source = NULL;
    thread->wait.queue_previous = NULL;
    thread->wait.queue_next = NULL;
    thread->wait.deadline_previous = NULL;
    thread->wait.deadline_next = NULL;
    thread->wait.deadline_ns = NEVA_DEADLINE_INFINITE;
    thread->wait.child_selector = 0;
    thread->wait.child_options = 0;
    thread->wait.child_selector_type = 0;
    thread->wait.child_selector_generation = 0;
    thread->wait.child_selector_id = 0;
}

static void deadline_enqueue_locked(NevaThread* thread) {
    if (!thread || thread->wait.deadline_ns == NEVA_DEADLINE_INFINITE) return;
    NevaThread* next = deadline_wait_head;
    while (next && next->wait.deadline_ns <= thread->wait.deadline_ns) {
        next = next->wait.deadline_next;
    }
    if (!next) {
        thread->wait.deadline_previous = deadline_wait_tail;
        thread->wait.deadline_next = NULL;
        if (deadline_wait_tail) deadline_wait_tail->wait.deadline_next = thread;
        else deadline_wait_head = thread;
        deadline_wait_tail = thread;
        return;
    }
    thread->wait.deadline_previous = next->wait.deadline_previous;
    thread->wait.deadline_next = next;
    if (next->wait.deadline_previous) {
        next->wait.deadline_previous->wait.deadline_next = thread;
    } else {
        deadline_wait_head = thread;
    }
    next->wait.deadline_previous = thread;
}

static void deadline_unlink_locked(NevaThread* thread) {
    if (!thread || (deadline_wait_head != thread
                    && thread->wait.deadline_previous == NULL
                    && thread->wait.deadline_next == NULL)) {
        return;
    }
    NevaThread* previous = thread->wait.deadline_previous;
    NevaThread* next = thread->wait.deadline_next;
    if (previous) previous->wait.deadline_next = next;
    else if (deadline_wait_head == thread) deadline_wait_head = next;
    if (next) next->wait.deadline_previous = previous;
    else if (deadline_wait_tail == thread) deadline_wait_tail = previous;
    thread->wait.deadline_previous = NULL;
    thread->wait.deadline_next = NULL;
}

static void event_unlink_waiter_locked(NevaEvent* event, NevaThread* thread) {
    event_state_unlink(event, thread);
}

static PagerRequestWaiter* wait_cancel_locked(NevaThread* thread,
                                              NevaStatus status,
                                              int make_runnable) {
    if (!thread || thread->wait.reason == BLOCK_REASON_NONE) return NULL;
    if (thread->wait.reason == BLOCK_REASON_PAGER) {
        return pager_wait_state_cancel(thread, make_runnable);
    }
    deadline_unlink_locked(thread);
    if (thread->wait.reason == BLOCK_REASON_EVENT) {
        event_unlink_waiter_locked((NevaEvent*)thread->wait.source, thread);
    }
    if (thread->kernel_sp && (thread->wait.reason == BLOCK_REASON_EVENT
                              || thread->wait.reason == BLOCK_REASON_SIGNAL
                              || thread->wait.reason == BLOCK_REASON_CHILD
                              || (status != NEVA_STATUS_OK
                                  && (thread->wait.reason
                                          == BLOCK_REASON_IPC_CALL
                                      || thread->wait.reason
                                          == BLOCK_REASON_IPC_ASYNC)))) {
        ((TrapFrame*)thread->kernel_sp)->x[0] = (uint64_t)(int64_t)status;
    }
    wait_reset_locked(thread);
    if (make_runnable) make_runnable_locked(thread);
    return NULL;
}

static void finish_pager_wait_cancel(PagerRequestWaiter* waiter) {
    if (!waiter) return;
    // Request termination cancels any queued delivery and resolves the exact
    // mapped grant owner. Do not retain a process pointer across cancellation.
    (void)pager_request_waiter_finish_scheduler_cancel(waiter, NULL);
}

NevaStatus scheduler_pager_wait_begin(PagerRequestWaiter* waiter) {
    if (!waiter) return NEVA_STATUS_INVALID_ARGUMENT;
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    NevaStatus status = pager_wait_state_begin(waiter);
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    return status;
}

NevaStatus scheduler_pager_wait_complete(PagerRequestWaiter* waiter,
                                         NevaStatus terminal_status) {
    if (!waiter) return NEVA_STATUS_INVALID_ARGUMENT;
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    NevaStatus status = pager_wait_state_complete(waiter, terminal_status);
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    if (status == NEVA_STATUS_OK) {
        pager_dependency_release(waiter->thread);
        pager_request_waiter_unpin(waiter);
        __asm__ volatile("sev" ::: "memory");
    }
    return status;
}

void scheduler_block_thread(NevaThread* thread, BlockReason reason) {
    scheduler_block_thread_until(thread, reason, NEVA_DEADLINE_INFINITE);
}

void scheduler_block_thread_until(NevaThread* thread, BlockReason reason,
                                  uint64_t deadline_ns) {
    if (!thread || reason == BLOCK_REASON_NONE) return;
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    if (thread->wait.reason == BLOCK_REASON_NONE
        && thread->state < THREAD_DYING) {
        thread->wait.reason = reason;
        thread->wait.deadline_ns = deadline_ns;
        deadline_enqueue_locked(thread);
        mark_blocked_locked(thread);
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
}

int scheduler_commit_current_block(NevaThread* thread) {
    if (!thread) return 0;
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    int must_switch = thread->state == THREAD_BLOCKED
        || thread->state == THREAD_STOPPED
        || thread->state >= THREAD_DYING;
    if (!must_switch && thread->state == THREAD_READY
        && cpulocal_current_thread() == thread) {
        thread->state = THREAD_RUNNING;
        thread->running_cpu = cpulocal_get()->cpu_id;
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    return must_switch;
}

void scheduler_cancel_current_block(NevaThread* thread) {
    if (!thread) return;
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    PagerRequestWaiter* pager_waiter = wait_cancel_locked(
        thread, NEVA_STATUS_CANCELLED, 0);
    if (thread->state == THREAD_BLOCKED) {
        thread->state = THREAD_RUNNING;
    } else if (thread->state == THREAD_STOPPED) {
        thread->stop_resume_state = THREAD_READY;
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    finish_pager_wait_cancel(pager_waiter);
}

// Unblock a protocol wait after its producer has filled the saved return frame.
void scheduler_unblock(NevaThread* t) {
    if (!t) return;
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    PagerRequestWaiter* pager_waiter = NULL;
    if (t->state == THREAD_BLOCKED || (t->state == THREAD_STOPPED
                                       && t->wait.reason != BLOCK_REASON_NONE)) {
        pager_waiter = wait_cancel_locked(t, NEVA_STATUS_OK, 1);
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    finish_pager_wait_cancel(pager_waiter);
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
    uint64_t now = timekeeping_monotonic_ns();
    NevaThread* service_timeouts[MAX_THREADS] = { 0 };
    BlockReason timeout_reasons[MAX_THREADS] = { 0 };
    uint32_t service_timeout_count = 0;
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);

    // Deadlines are sorted and use the system-wide architectural counter, so
    // every local timer can service the head without scanning the thread table.
    while (deadline_wait_head && now >= deadline_wait_head->wait.deadline_ns) {
        NevaThread* thread = deadline_wait_head;
        if (thread->wait.reason == BLOCK_REASON_SLEEP) {
            wait_cancel_locked(thread, NEVA_STATUS_OK, 1);
        } else if (thread->wait.reason == BLOCK_REASON_EVENT
                   || thread->wait.reason == BLOCK_REASON_CHILD) {
            if (thread->wait.reason == BLOCK_REASON_EVENT) {
                audit_metric_add(AUDIT_METRIC_EVENT_WAKE_TIMED_OUT, 1);
            }
            wait_cancel_locked(thread, NEVA_STATUS_TIMED_OUT, 1);
        } else if (thread->wait.reason == BLOCK_REASON_IPC_CALL
                   || thread->wait.reason == BLOCK_REASON_IPC_ASYNC) {
            deadline_unlink_locked(thread);
            thread->wait.deadline_ns = NEVA_DEADLINE_INFINITE;
            if (service_timeout_count < MAX_THREADS) {
                service_timeouts[service_timeout_count] = thread;
                timeout_reasons[service_timeout_count] = thread->wait.reason;
                service_timeout_count++;
            }
        } else {
            deadline_unlink_locked(thread);
        }
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    for (uint32_t i = 0; i < service_timeout_count; i++) {
        NevaThread* thread = service_timeouts[i];
        BlockReason reason = timeout_reasons[i];
        if (!service_wait_timed_out(thread, reason)) continue;
        flags = spinlock_acquire_irqsave(&g_sched_lock);
        if ((thread->state == THREAD_BLOCKED || thread->state == THREAD_STOPPED)
            && thread->wait.reason == reason) {
            wait_cancel_locked(thread, NEVA_STATUS_TIMED_OUT, 1);
        }
        spinlock_release(&g_sched_lock);
        spinlock_irq_restore(flags);
    }
}

void scheduler_sleep_current(NevaThread* thread, uint64_t milliseconds) {
    if (!thread || milliseconds == 0) return;
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    if (thread->wait.reason == BLOCK_REASON_NONE
        && thread->state < THREAD_DYING) {
        thread->wait.reason = BLOCK_REASON_SLEEP;
        thread->wait.deadline_ns = timekeeping_deadline_after_ms_ns(milliseconds);
        deadline_enqueue_locked(thread);
        mark_blocked_locked(thread);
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

static int deliverable_signal_locked(const NevaThread* thread) {
    if (!thread || thread->signals.in_signal) return 0;
    uint32_t pending = thread->signals.pending & ~thread->signals.blocked;
    for (int signal_number = 1; signal_number < NSIG; signal_number++) {
        if ((pending & (1U << signal_number)) != 0
            && thread->signals.handlers[signal_number] != SIG_IGN) {
            if (thread->signals.handlers[signal_number] == SIG_DFL
                && (signal_number == SIGCHLD || signal_number == SIGCONT)) continue;
            return signal_number;
        }
    }
    return 0;
}

static void event_enqueue_locked(NevaEvent* event, NevaThread* thread) {
    event_state_enqueue(event, thread);
}

void scheduler_signal_action(NevaThread* thread, int sig, sighandler_t handler,
                             uint32_t mask, int update, TrapFrame* frame) {
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    frame->x[0] = (uintptr_t)thread->signals.handlers[sig];
    frame->x[1] = thread->signals.handler_masks[sig];
    if (update) {
        thread->signals.handlers[sig] = handler;
        thread->signals.handler_masks[sig] = mask
            & (((1U << NSIG) - 2U) & ~((1U << SIGKILL) | (1U << SIGSTOP)));
        if (handler == SIG_IGN) thread->signals.pending &= ~(1U << sig);
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
}

uint32_t scheduler_signal_mask(NevaThread* thread, int operation, uint32_t mask) {
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    uint32_t old = thread->signals.blocked;
    mask &= ((1U << NSIG) - 2U) & ~((1U << SIGKILL) | (1U << SIGSTOP));
    if (operation == 0) thread->signals.blocked |= mask;
    if (operation == 1) thread->signals.blocked &= ~mask;
    if (operation == 2) thread->signals.blocked = mask;
    int changed = 0;
    uint32_t stops = thread->signals.pending & ~thread->signals.blocked
        & ((1U << SIGTSTP) | (1U << SIGTTIN) | (1U << SIGTTOU));
    for (int sig = SIGTSTP; sig <= SIGTTOU; sig++) {
        if ((stops & (1U << sig)) && thread->signals.handlers[sig] == SIG_DFL) {
            if (apply_job_signal_locked(thread, sig, 0, &changed) == NEVA_STATUS_OK) {
                thread->signals.pending &= ~(1U << sig);
            }
            break;
        }
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    if (changed) { service_process_signal_state(thread); gic_send_reschedule(); }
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
    thread->signals.blocked = mask & (((1U << NSIG) - 2U)
        & ~((1U << SIGKILL) | (1U << SIGSTOP)));
    int blocked = !deliverable_signal_locked(thread);
    if (blocked) {
        thread->wait.reason = BLOCK_REASON_SIGNAL;
        thread->wait.deadline_ns = NEVA_DEADLINE_INFINITE;
        mark_blocked_locked(thread);
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    return blocked;
}

static void event_complete_locked(NevaThread* thread, NevaStatus status) {
    if (!thread || thread->wait.reason != BLOCK_REASON_EVENT) return;
    event_unlink_waiter_locked((NevaEvent*)thread->wait.source, thread);
    deadline_unlink_locked(thread);
    if (thread->kernel_sp) {
        ((TrapFrame*)thread->kernel_sp)->x[0] = (uint64_t)(int64_t)status;
    }
    wait_reset_locked(thread);
    make_runnable_locked(thread);
}

NevaStatus scheduler_event_signal(NevaEvent* event, uint64_t count) {
    if (!event || count == 0) return NEVA_STATUS_INVALID_ARGUMENT;
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    if (event->destroyed) {
        spinlock_release(&g_sched_lock);
        spinlock_irq_restore(flags);
        return NEVA_STATUS_PEER_CLOSED;
    }

    uint64_t delivered = 0;
    NevaStatus prepared = event_state_prepare_signal(event, count, &delivered);
    if (prepared != NEVA_STATUS_OK) {
        spinlock_release(&g_sched_lock);
        spinlock_irq_restore(flags);
        return prepared;
    }

    for (uint64_t i = 0; i < delivered; i++) {
        NevaThread* waiter = event->wait_head;
        event_complete_locked(waiter, NEVA_STATUS_OK);
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    audit_metric_add(AUDIT_METRIC_EVENT_WAKE_SIGNALED, delivered);
    if (delivered != 0) __asm__ volatile("sev" ::: "memory");
    return NEVA_STATUS_OK;
}

NevaStatus scheduler_event_complete(NevaEvent* event, NevaStatus status) {
    if (!event || (status != NEVA_STATUS_OK && status != NEVA_STATUS_IO
                   && status != NEVA_STATUS_BUSY
                   && status != NEVA_STATUS_PEER_CLOSED
                   && status != NEVA_STATUS_PEER_RESTARTED
                   && status != NEVA_STATUS_CANCELLED)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    NevaStatus result = event_state_mark_completed(event, status);
    uint64_t woke = 0;
    while (result == NEVA_STATUS_OK && event->wait_head) {
        event_complete_locked(event->wait_head, status);
        woke++;
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    audit_metric_add(AUDIT_METRIC_EVENT_WAKE_COMPLETED, woke);
    if (woke) __asm__ volatile("sev" ::: "memory");
    return result;
}

NevaStatus scheduler_event_wait(NevaEvent* event, NevaThread* thread,
                                uint64_t deadline_ns, uint32_t flags,
                                TrapFrame* frame, int* blocked_out) {
    if (!event || !thread || !frame || !blocked_out
        || (flags & ~EVENT_WAIT_FLAGS_MASK) != 0
        || ((flags & EVENT_WAIT_PEEK) && !(flags & EVENT_WAIT_NONBLOCK))) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }

    *blocked_out = 0;
    uint64_t irq_state = spinlock_acquire_irqsave(&g_sched_lock);
    NevaStatus status;
    if (thread->state >= THREAD_DYING) {
        // A remote kill may win while the current CPU is entering this wait.
        // Preserve the terminal state and make the trap path switch away so
        // scheduler_switch() can perform the owning-CPU teardown.
        status = NEVA_STATUS_CANCELLED;
        *blocked_out = 1;
    } else if ((flags & EVENT_WAIT_SIGNAL_EPOCH)
               && frame->x[3] != thread->signals.delivery_epoch) {
        // An EL0 service-backed operation may have handled a signal between
        // its readiness query and this wait. Do not lose that interruption.
        status = NEVA_STATUS_INTERRUPTED;
    } else {
        status = flags & EVENT_WAIT_PEEK ? event_state_peek(event) : event_state_consume(event);
    }
    if (status == NEVA_STATUS_WOULD_BLOCK
        && (flags & EVENT_WAIT_NONBLOCK) != 0) {
        status = NEVA_STATUS_WOULD_BLOCK;
    } else if (status == NEVA_STATUS_WOULD_BLOCK
               && deliverable_signal_locked(thread)) {
        status = NEVA_STATUS_INTERRUPTED;
        audit_metric_add(AUDIT_METRIC_EVENT_WAKE_INTERRUPTED, 1);
    } else if (status == NEVA_STATUS_WOULD_BLOCK
               && deadline_ns != NEVA_DEADLINE_INFINITE
               && timekeeping_monotonic_ns() >= deadline_ns) {
        status = NEVA_STATUS_TIMED_OUT;
    } else if (status == NEVA_STATUS_WOULD_BLOCK
               && thread->wait.reason != BLOCK_REASON_NONE) {
        status = NEVA_STATUS_BUSY;
    } else if (status == NEVA_STATUS_WOULD_BLOCK) {
        thread->wait.reason = BLOCK_REASON_EVENT;
        thread->wait.deadline_ns = deadline_ns;
        event_enqueue_locked(event, thread);
        deadline_enqueue_locked(thread);
        mark_blocked_locked(thread);
        *blocked_out = 1;
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(irq_state);
    return status;
}

void scheduler_event_destroy(NevaEvent* event) {
    if (!event) return;
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    event_state_mark_destroyed(event);
    uint64_t woke = 0;
    while (event->wait_head) {
        event_complete_locked(event->wait_head, NEVA_STATUS_PEER_CLOSED);
        woke++;
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    audit_metric_add(AUDIT_METRIC_EVENT_WAKE_REVOKED, woke);
    if (woke) __asm__ volatile("sev" ::: "memory");
}

void scheduler_event_capability_removed(NevaEvent* event,
                                        uint32_t holder_pid) {
    if (!event || holder_pid == 0) return;
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    for (NevaThread* waiter = event->wait_head; waiter;
         waiter = waiter->wait.queue_next) {
        if (waiter->id == holder_pid) {
            event_complete_locked(waiter, NEVA_STATUS_PEER_CLOSED);
            spinlock_release(&g_sched_lock);
            spinlock_irq_restore(flags);
            audit_metric_add(AUDIT_METRIC_EVENT_WAKE_REVOKED, 1);
            __asm__ volatile("sev" ::: "memory");
            return;
        }
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
}

static int child_selected_locked(const NevaThread* parent,
                                 const NevaThread* child,
                                 uint32_t selector_type,
                                 uint64_t selector_id,
                                 uint32_t selector_generation) {
    if (!parent || !child || child->parent_pid != parent->id) return 0;
    if (selector_type == 0) {
        return selector_id == 0 || selector_id == child->id;
    }
    return service_process_wait_matches(child, selector_type, selector_id,
                                        selector_generation);
}

static int report_kind_requested(uint32_t options, uint32_t kind) {
    if (kind == WAIT_KIND_STOPPED) return (options & WAIT_REPORT_STOPPED) != 0;
    if (kind == WAIT_KIND_CONTINUED) {
        return (options & WAIT_REPORT_CONTINUED) != 0;
    }
    return kind == WAIT_KIND_EXITED && (options & WAIT_REPORT_EXITED) != 0;
}

typedef struct {
    NevaThread* child;
    uint32_t report_index;
    uint64_t order;
    uint8_t exit_report;
} SelectedChildReport;

static int find_child_report_locked(NevaThread* parent,
                                    uint32_t selector_type,
                                    uint64_t selector_id,
                                    uint32_t selector_generation,
                                    uint32_t options,
                                    SelectedChildReport* selected,
                                    int* matching_children) {
    if (selected) *selected = (SelectedChildReport){ 0 };
    if (matching_children) *matching_children = 0;
    for (int i = 0; i < thread_count; i++) {
        NevaThread* child = threads[i];
        if (!child_selected_locked(parent, child, selector_type, selector_id,
                                   selector_generation)) {
            continue;
        }
        if (matching_children) *matching_children = 1;
        for (uint32_t report = 0; report < child->child_report_count; report++) {
            uint32_t slot = (child->child_report_head + report)
                % (NEVA_PROCESS_REPORT_MAX + 1U);
            ChildStateReport* candidate = &child->child_reports[slot];
            if (!report_kind_requested(options, candidate->kind)) continue;
            if (!selected || !selected->child
                || candidate->order < selected->order) {
                *selected = (SelectedChildReport){
                    .child = child,
                    .report_index = report,
                    .order = candidate->order,
                };
            }
            break;
        }
        if (child->state == THREAD_ZOMBIE && child->resources_released
            && report_kind_requested(options, WAIT_KIND_EXITED)
            && (!selected || !selected->child
                || child->wait_sequence < selected->order)) {
            *selected = (SelectedChildReport){
                .child = child,
                .order = child->wait_sequence,
                .exit_report = 1,
            };
        }
    }
    return selected && selected->child;
}

static void consume_nonterminal_report_locked(NevaThread* parent,
                                              NevaThread* child,
                                              uint32_t report_index,
                                              int make_runnable) {
    uint32_t slot = (child->child_report_head + report_index)
        % (NEVA_PROCESS_REPORT_MAX + 1U);
    ChildStateReport report = child->child_reports[slot];
    TrapFrame* frame = (TrapFrame*)parent->kernel_sp;
    if (frame) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_OK;
        frame->x[1] = child->id;
        frame->x[2] = (uint64_t)(int64_t)report.status;
        frame->x[3] = report.kind;
        frame->x[4] = 0;
    }
    for (uint32_t index = report_index + 1U;
         index < child->child_report_count; index++) {
        uint32_t from = (child->child_report_head + index)
            % (NEVA_PROCESS_REPORT_MAX + 1U);
        uint32_t to = (child->child_report_head + index - 1U)
            % (NEVA_PROCESS_REPORT_MAX + 1U);
        child->child_reports[to] = child->child_reports[from];
    }
    child->child_report_count--;
    deadline_unlink_locked(parent);
    wait_reset_locked(parent);
    if (make_runnable) make_runnable_locked(parent);
}

static void consume_child_report_locked(NevaThread* parent,
                                        NevaThread* child,
                                        int make_runnable) {
    TrapFrame* frame = (TrapFrame*)parent->kernel_sp;
    if (frame) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_OK;
        frame->x[1] = child->id;
        frame->x[2] = (uint64_t)(int64_t)child->exit_code;
        frame->x[3] = WAIT_KIND_EXITED;
        frame->x[4] = child->exit_signal;
    }
    deadline_unlink_locked(parent);
    wait_reset_locked(parent);
    if (make_runnable) make_runnable_locked(parent);
    child->parent_pid = 0;
    child->state = THREAD_REAPABLE;
    child->reap_requested = 1;
}

static void complete_parent_wait_locked(NevaThread* child,
                                        DeferredWaitCompletion* completion) {
    if (!child || !completion || completion->parent
        || !child->resources_released || child->parent_pid == 0
        || child->state != THREAD_ZOMBIE) {
        return;
    }
    for (int i = 0; i < thread_count; i++) {
        NevaThread* parent = threads[i];
        if (!parent || parent->id != child->parent_pid
            || parent->state != THREAD_BLOCKED
            || parent->wait.reason != BLOCK_REASON_CHILD) {
            continue;
        }
        SelectedChildReport selected;
        int matching = 0;
        if (!find_child_report_locked(
                parent, parent->wait.child_selector_type,
                parent->wait.child_selector_id,
                parent->wait.child_selector_generation,
                parent->wait.child_options, &selected, &matching)
            || !selected.exit_report) continue;
        NevaThread* oldest = selected.child;
        if (!oldest->resources_released || oldest->lifecycle_refs != 0
            || thread_handed_off_locked(oldest)
            || parent->lifecycle_refs == UINT16_MAX) {
            return;
        }
        parent->lifecycle_refs++;
        consume_child_report_locked(parent, oldest, 0);
        completion->parent = parent;
        completion->child = oldest;
        return;
    }
}

static void complete_parent_nonterminal_wait_locked(NevaThread* child) {
    if (!child || child->parent_pid == 0) return;
    for (int i = 0; i < thread_count; i++) {
        NevaThread* parent = threads[i];
        if (!parent || parent->id != child->parent_pid
            || (parent->state != THREAD_BLOCKED
                && parent->state != THREAD_STOPPED)
            || parent->wait.reason != BLOCK_REASON_CHILD) {
            continue;
        }
        SelectedChildReport selected;
        int matching = 0;
        if (find_child_report_locked(
                parent, parent->wait.child_selector_type,
                parent->wait.child_selector_id,
                parent->wait.child_selector_generation,
                parent->wait.child_options, &selected, &matching)
            && !selected.exit_report) {
            consume_nonterminal_report_locked(
                parent, selected.child, selected.report_index, 1);
        }
        return;
    }
}

static NevaStatus scheduler_wait_child_selected(
    NevaThread* parent, uint32_t selector_type, uint64_t selector_id,
    uint32_t selector_generation, uint32_t options, uint64_t deadline_ns,
    TrapFrame* frame, int* blocked_out) {
    if (!parent || !frame || !blocked_out) return NEVA_STATUS_INVALID_ARGUMENT;
    scheduler_reap_deferred();
    *blocked_out = 0;
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    SelectedChildReport selected;
    int matching_children = 0;
    (void)find_child_report_locked(parent, selector_type, selector_id,
                                   selector_generation, options, &selected,
                                   &matching_children);
    NevaThread* free_thread = NULL;
    NevaStatus status;
    if (parent->state >= THREAD_DYING) {
        status = NEVA_STATUS_CANCELLED;
        *blocked_out = 1;
    } else if (selected.child && selected.exit_report) {
        // The syscall caller is still the currently running thread. Only a
        // previously blocked waiter is made runnable by an asynchronous report.
        consume_child_report_locked(parent, selected.child, 0);
        if (selected.child->lifecycle_refs == 0
            && !thread_handed_off_locked(selected.child)) {
            for (int i = 0; i < thread_count; i++) {
                if (threads[i] == selected.child) {
                    threads[i] = NULL;
                    free_thread = selected.child;
                    break;
                }
            }
        }
        status = NEVA_STATUS_OK;
    } else if (selected.child) {
        consume_nonterminal_report_locked(parent, selected.child,
                                          selected.report_index, 0);
        status = NEVA_STATUS_OK;
    } else if (!matching_children) {
        status = NEVA_STATUS_NO_CHILD;
    } else if ((options & WAIT_NOHANG) != 0) {
        status = NEVA_STATUS_WOULD_BLOCK;
    } else if (deliverable_signal_locked(parent)) {
        status = NEVA_STATUS_INTERRUPTED;
    } else if (deadline_ns != NEVA_DEADLINE_INFINITE
               && timekeeping_monotonic_ns() >= deadline_ns) {
        status = NEVA_STATUS_TIMED_OUT;
    } else if (parent->wait.reason != BLOCK_REASON_NONE) {
        status = NEVA_STATUS_BUSY;
    } else {
        parent->wait.reason = BLOCK_REASON_CHILD;
        parent->wait.deadline_ns = deadline_ns;
        parent->wait.child_selector = selector_type == 0
            ? (uint32_t)selector_id : 0;
        parent->wait.child_options = options;
        parent->wait.child_selector_type = selector_type;
        parent->wait.child_selector_id = selector_id;
        parent->wait.child_selector_generation = selector_generation;
        deadline_enqueue_locked(parent);
        mark_blocked_locked(parent);
        *blocked_out = 1;
        status = NEVA_STATUS_OK;
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    if (free_thread) {
        extern void kfree_thread_owned(NevaThread* owner);
        kfree_thread_owned(free_thread);
    }
    return status;
}

NevaStatus scheduler_wait_child(NevaThread* parent, uint32_t child_selector,
                                uint32_t options, uint64_t deadline_ns,
                                TrapFrame* frame, int* blocked_out) {
    return scheduler_wait_child_selected(parent, 0, child_selector, 0,
                                         options, deadline_ns, frame,
                                         blocked_out);
}

NevaStatus scheduler_wait_child_capability(
    NevaThread* parent, uint32_t selector_type, uint64_t selector_id,
    uint32_t selector_generation, uint32_t options, uint64_t deadline_ns,
    TrapFrame* frame, int* blocked_out) {
    if ((selector_type != NEVA_OBJECT_PROCESS
         && selector_type != NEVA_OBJECT_PROCESS_GROUP)
        || selector_id == 0 || selector_generation == 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    return scheduler_wait_child_selected(
        parent, selector_type, selector_id, selector_generation, options,
        deadline_ns, frame, blocked_out);
}

static NevaThread* parent_thread_locked(const NevaThread* child) {
    if (!child || child->parent_pid == 0) return NULL;
    for (int i = 0; i < thread_count; i++) {
        if (threads[i] && threads[i]->id == child->parent_pid
            && threads[i]->state < THREAD_ZOMBIE) {
            return threads[i];
        }
    }
    return NULL;
}

static int transition_report_capacity_locked(const NevaThread* thread) {
    return !parent_thread_locked(thread)
        || thread->child_report_count < NEVA_PROCESS_REPORT_MAX;
}

static void enqueue_transition_report_locked(NevaThread* thread,
                                             uint32_t kind,
                                             int32_t status,
                                             uint64_t sequence) {
    NevaThread* parent = parent_thread_locked(thread);
    if (!parent) return;
    KASSERT(thread->child_report_count < NEVA_PROCESS_REPORT_MAX + 1U, "child report overflow");
    uint32_t slot = (thread->child_report_head + thread->child_report_count)
        % (NEVA_PROCESS_REPORT_MAX + 1U);
    thread->child_reports[slot] = (ChildStateReport){
        .order = next_wait_sequence++,
        .sequence = sequence,
        .process_generation = service_process_generation(thread),
        .kind = kind,
        .status = status,
    };
    if (next_wait_sequence == 0) next_wait_sequence = 1;
    thread->child_report_count++;
    complete_parent_nonterminal_wait_locked(thread);
    notify_sigchld_locked(thread);
}

static int signal_stops_by_default(const NevaThread* thread,
                                   int signal_number) {
    if (signal_number == SIGSTOP) return 1;
    if (signal_number != SIGTSTP && signal_number != SIGTTIN
        && signal_number != SIGTTOU) return 0;
    if (thread->signals.blocked & (1U << signal_number)) return 0;
    return thread->signals.handlers[signal_number] == SIG_DFL;
}

static NevaStatus apply_job_signal_locked(NevaThread* thread,
                                          int signal_number,
                                          int capacity_checked,
                                          int* changed_out) {
    *changed_out = 0;
    if (!thread || thread->state >= THREAD_DYING) return NEVA_STATUS_STALE;
    if (signal_number == SIGCONT) {
        thread->signals.pending &= ~((1U << SIGSTOP) | (1U << SIGTSTP)
            | (1U << SIGTTIN) | (1U << SIGTTOU));
        if (thread->state == THREAD_STOPPED) {
            if (!capacity_checked && !transition_report_capacity_locked(thread)) {
                return NEVA_STATUS_LIMIT_REACHED;
            }
            ThreadState restored = thread->stop_resume_state;
            if (restored == THREAD_RUNNING || restored == THREAD_STOPPED) {
                restored = THREAD_READY;
            }
            thread->state = restored;
            uint64_t sequence = service_process_record_transition(
                thread, NEVA_PROCESS_RUNNING,
                NEVA_PROCESS_TRANSITION_CONTINUED);
            enqueue_transition_report_locked(
                thread, WAIT_KIND_CONTINUED, SIGCONT, sequence);
            *changed_out = 1;
        }
        sighandler_t handler = thread->signals.handlers[SIGCONT];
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
        if (!capacity_checked && !transition_report_capacity_locked(thread)) {
            return NEVA_STATUS_LIMIT_REACHED;
        }
        thread->signals.pending &= ~(1U << signal_number);
        thread->stop_resume_state = thread->state == THREAD_RUNNING
            ? THREAD_READY : thread->state;
        thread->state = THREAD_STOPPED;
        uint64_t sequence = service_process_record_transition(
            thread, NEVA_PROCESS_STOPPED,
            NEVA_PROCESS_TRANSITION_STOPPED);
        enqueue_transition_report_locked(
            thread, WAIT_KIND_STOPPED, signal_number, sequence);
        *changed_out = 1;
        return NEVA_STATUS_OK;
    }
    if (thread->signals.handlers[signal_number] == SIG_IGN) {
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
    NevaStatus status = apply_job_signal_locked(
        thread, signal_number, mandatory, &changed);
    PagerRequestWaiter* pager_waiter = NULL;
    int ordinary = !signal_stops_by_default(thread, signal_number);
    int deliverable = deliverable_signal_locked(thread);
    if (status == NEVA_STATUS_OK && ordinary && deliverable
        && (thread->state == THREAD_BLOCKED
            || (thread->state == THREAD_STOPPED
                && thread->wait.reason != BLOCK_REASON_NONE))) {
        if (thread->wait.reason == BLOCK_REASON_EVENT
            || thread->wait.reason == BLOCK_REASON_SIGNAL
            || thread->wait.reason == BLOCK_REASON_CHILD) {
            if (thread->wait.reason == BLOCK_REASON_EVENT) {
                audit_metric_add(AUDIT_METRIC_EVENT_WAKE_INTERRUPTED, 1);
            }
            pager_waiter = wait_cancel_locked(
                thread, NEVA_STATUS_INTERRUPTED, 1);
        } else if (thread->signals.handlers[deliverable] == SIG_DFL
                   || (thread->wait.reason != BLOCK_REASON_IPC_CALL
                   && thread->wait.reason != BLOCK_REASON_IPC_RECEIVE
                   && thread->wait.reason != BLOCK_REASON_IPC_ASYNC)) {
            // IPC owns its reply frame and borrowed resources until completion.
            // Waking here would return syscall input registers and permit a
            // later reply to overwrite an unrelated handler/syscall frame.
            // Keep the signal pending; reply/timeout/peer teardown releases it.
            // Default-fatal delivery cannot return to EL0 and retains its
            // existing wake/termination path, including IPC resource teardown.
            pager_waiter = wait_cancel_locked(thread, NEVA_STATUS_OK, 1);
        }
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    finish_pager_wait_cancel(pager_waiter);
    if (changed) service_process_signal_state(thread);
    if (status == NEVA_STATUS_OK) {
        if (changed) gic_send_reschedule();
        __asm__ volatile("sev" ::: "memory");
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
    if ((member_count > 0 && !members) || member_count > MAX_THREADS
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
        if (transitions && !transition_report_capacity_locked(thread)) {
            status = NEVA_STATUS_LIMIT_REACHED;
            break;
        }
    }
    uint8_t changed[MAX_THREADS] = { 0 };
    if (status == NEVA_STATUS_OK) {
        for (uint32_t i = 0; i < member_count; i++) {
            int member_changed = 0;
            status = apply_job_signal_locked(
                members[i], signal_number, 1, &member_changed);
            if (status == NEVA_STATUS_OK && deliverable_signal_locked(members[i])
                && (members[i]->wait.reason == BLOCK_REASON_EVENT
                    || members[i]->wait.reason == BLOCK_REASON_CHILD
                    || members[i]->wait.reason == BLOCK_REASON_SIGNAL)) {
                (void)wait_cancel_locked(members[i], NEVA_STATUS_INTERRUPTED, 1);
            }
            changed[i] = (uint8_t)member_changed;
            if (status != NEVA_STATUS_OK) break;
        }
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    if (status != NEVA_STATUS_OK) return status;
    int reschedule = 0;
    for (uint32_t i = 0; i < member_count; i++) {
        if (!changed[i]) continue;
        service_process_signal_state(members[i]);
        reschedule = 1;
    }
    if (reschedule) gic_send_reschedule();
    __asm__ volatile("sev" ::: "memory");
    return NEVA_STATUS_OK;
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
            wait_reset_locked(peer);
            make_runnable_locked(peer);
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
                wait_reset_locked(peer);
                make_runnable_locked(peer);
            }
        }
    }
}

static PagerRequestWaiter* stop_thread_locked(NevaThread* thread,
                                              int exit_code) {
    if (!thread || thread->state >= THREAD_ZOMBIE) return NULL;
    ipc_notify_peer_death_locked(thread->id);
    PagerRequestWaiter* pager_waiter = wait_cancel_locked(
        thread, NEVA_STATUS_CANCELLED, 0);
    thread->exit_code = exit_code;
    thread->wait_sequence = next_wait_sequence++;
    if (next_wait_sequence == 0) next_wait_sequence = 1;
    thread->running_cpu = THREAD_CPU_NONE;
    thread->state = parent_alive_locked(thread) ? THREAD_ZOMBIE : THREAD_REAPABLE;
    thread->reap_requested = thread->state == THREAD_REAPABLE;
    service_process_stopped(thread, exit_code);

    // A dying parent can no longer wait. Detach living children and make
    // already-stopped children immediately reapable.
    for (int i = 0; i < thread_count; i++) {
        NevaThread* child = threads[i];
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

static int thread_handed_off_locked(const NevaThread* thread) {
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
static uint32_t thread_owner_cpu_locked(const NevaThread* thread) {
    for (uint32_t cpu = 0; cpu < g_cpu_count; cpu++) {
        if (g_cpu_locals[cpu].current_thread == thread) return cpu;
    }
    return THREAD_CPU_NONE;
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
        DeferredWaitCompletion completion = { 0 };
        if (needs_resource_release) notify_sigchld_locked(candidate);
        complete_parent_wait_locked(candidate, &completion);
        NevaThread* reaped = completion.child ? completion.child : candidate;
        if (reaped->state == THREAD_REAPABLE
            && reaped->lifecycle_refs == 0
            && !thread_handed_off_locked(reaped)) {
            for (int i = 0; i < thread_count; i++) {
                if (threads[i] == reaped) {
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
            kfree_thread_owned(reaped);
        }
        if (completion.parent) {
            flags = spinlock_acquire_irqsave(&g_sched_lock);
            if ((completion.parent->state == THREAD_BLOCKED
                 || completion.parent->state == THREAD_STOPPED)
                && completion.parent->wait.reason == BLOCK_REASON_NONE) {
                make_runnable_locked(completion.parent);
            }
            completion.parent->lifecycle_refs--;
            spinlock_release(&g_sched_lock);
            spinlock_irq_restore(flags);
            __asm__ volatile("sev" ::: "memory");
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
    PagerRequestWaiter* pager_waiter = NULL;
    for (int i = 0; i < thread_count; i++) {
        NevaThread* target = threads[i];
        if (!target || target->id != pid || target->state >= THREAD_DYING) continue;
        target->exit_signal = signal_number;
        uint32_t owner_cpu = thread_owner_cpu_locked(target);
        if (target->state == THREAD_RUNNING && owner_cpu != THREAD_CPU_NONE) {
            target->state = THREAD_DYING;
            target->exit_code = exit_code;
            target->running_cpu = owner_cpu;
        } else {
            pager_waiter = stop_thread_locked(target, exit_code);
        }
        result = 0;
        break;
    }
    spinlock_release(&g_sched_lock);
    ipc_rendezvous_unlock(ipc_flags);
    finish_pager_wait_cancel(pager_waiter);
    if (result == 0) {
        gic_send_reschedule();
        __asm__ volatile("sev" ::: "memory");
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
    for (int i = 0; i < thread_count; i++) {
        NevaThread* target = threads[i];
        if (!target || target->id != pid || target->state != THREAD_BLOCKED
            || target->wait.reason != BLOCK_REASON_NONE) {
            continue;
        }
        target->state = THREAD_READY;
        result = 0;
        break;
    }
    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    if (result == 0) __asm__ volatile("sev" ::: "memory");
    return result;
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
    PagerRequestWaiter* pager_waiter = NULL;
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
        } else if (previous->state == THREAD_STOPPED) {
            previous->running_cpu = THREAD_CPU_NONE;
        } else if (previous->state == THREAD_DYING) {
            pager_waiter = stop_thread_locked(previous, previous->exit_code);
        } else {
            previous->running_cpu = THREAD_CPU_NONE;
        }

        fp_context_save(&previous->fp_state);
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
        finish_pager_wait_cancel(pager_waiter);
        // Keep IRQs masked until scheduler_enter_idle_stack installs the
        // durable per-CPU idle stack.
        scheduler_enter_idle_stack(idle_sp);
    }

    cl->current_thread = threads[next];
    cl->current_thread->state = THREAD_RUNNING;
    cl->current_thread->running_cpu = cl->cpu_id;

    // Switch TTBR0 if the new thread has its own address space
    switch_ttbr0(cl->current_thread->address_space);

    fp_context_restore(&cl->current_thread->fp_state);

    spinlock_release(&g_sched_lock);
    ipc_rendezvous_release();
    finish_pager_wait_cancel(pager_waiter);
    // Keep IRQs masked until the assembly epilogue installs the selected
    // kernel stack and eret restores that thread's saved PSTATE.

    // Return the new stack pointer
    return cl->current_thread->kernel_sp;
}
[[noreturn]] void scheduler_kill_current(int exit_code) {
    (void)ipc_rendezvous_lock();
    (void)spinlock_acquire_irqsave(&g_sched_lock);
    CpuLocal* cl = cpulocal_get();
    NevaThread* dead = cl->current_thread;
    PagerRequestWaiter* pager_waiter = NULL;
    int start = 0;
    if (dead) {
        dead->exit_code = exit_code;
        for (int i = 0; i < thread_count; i++) {
            if (threads[i] == dead) {
                start = (i + 1) % thread_count;
                break;
            }
        }
        pager_waiter = stop_thread_locked(dead, exit_code);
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
        fp_context_restore(&cl->current_thread->fp_state);
        target_sp = cl->current_thread->kernel_sp;
    } else {
        cl->current_thread = NULL;
        switch_ttbr0(NULL);
    }
    spinlock_release(&g_sched_lock);
    ipc_rendezvous_release();
    finish_pager_wait_cancel(pager_waiter);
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
        fp_context_restore(&cl->current_thread->fp_state);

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
                fp_context_restore(&cl->current_thread->fp_state);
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

        // Lock release sends SEV, including to this CPU. WFE here therefore
        // consumes our own event and turns idle CPUs into scheduler-lock
        // spinners. Every online scheduler CPU has a periodic 1 ms timer;
        // WFI ignores lock events and bounds discovery of newly runnable work
        // by the next tick, including work published just before this wait.
        __asm__ volatile("dsb ish\nwfi" ::: "memory");
    }
}
