//
// Signal delivery for Neva OS
//
// Implements signal pending check and delivery by forging trap frames.
//

#include "signal.h"
#include "signal_runtime.h"
#include "arch_trap.h"
#include "event.h"
#include "service_runtime.h"
#include "thread.h"
#include "mmu.h"
#include "debug.h"
#include <stdint.h>
#include <stddef.h>

int signal_generation_suppressed(const SignalState* state, int sig) {
    return state && sig > 0 && sig < NSIG
        && (state->handlers[sig] == SIG_IGN
            || (state->blocked & (1ULL << (unsigned int)sig)) != 0ULL);
}

static inline int lowest_signal(uint64_t pending) {
    pending &= ~1ULL; // Signal 0 is invalid; NSIG == 64 covers bits 1..63.
    return pending ? __builtin_ctzll(pending) : 0;
}

static inline void signal_clear_pending_bit(NevaThread* t, NevaThread* leader,
                                            int sig) {
    uint64_t bit = 1ULL << (unsigned int)sig;
    if ((t->signals.pending & bit) != 0ULL) {
        t->signals.pending &= ~bit;
    } else {
        leader->signals.process_pending &= ~bit;
    }
}

// Check if a signal is pending and not blocked.
// Returns the lowest pending signal number, or 0 if none.
int signal_check_pending(NevaThread* t) {
    if (!t || !t->address_space) return 0;
    if (t->signals.in_signal) return 0;  // No nested signals

    NevaThread* leader = thread_process_leader(t);
    uint64_t deliverable = (t->signals.pending | leader->signals.process_pending)
        & ~t->signals.blocked;
    return lowest_signal(deliverable);
}

// Deliver a signal by modifying the trap frame.
// Saves the current frame, forges a new one to enter the signal handler.
uint64_t signal_deliver(TrapFrame* frame, int sig, NevaThread* t) {
    NevaThread* leader = thread_process_leader(t);
    sighandler_t handler = leader->signals.handlers[sig];
    uint64_t bit = 1ULL << (unsigned int)sig;

    if (handler == SIG_IGN) {
        signal_clear_pending_bit(t, leader, sig);
        t->signals.synchronous &= ~bit;
        return (uint64_t)frame;
    }

    if (handler == SIG_DFL) {
        // Default action: terminate (handled by caller via scheduler_kill_current)
        return (uint64_t)frame;
    }

    // Save the current trap frame for sigreturn (word-sized struct copy)
    t->signals.saved_frame = *frame;
    fp_context_save(&t->signals.saved_fp_state);

    t->signals.in_signal = 1;
    t->signals.delivery_epoch++;
    t->signals.saved_mask = t->signals.suspended_mask
        ? t->signals.suspend_mask : t->signals.blocked;
    t->signals.suspended_mask = 0;
    t->signals.blocked |= (leader->signals.handler_masks[sig] | bit)
        & NEVA_SIGNAL_MASK_ALL;
    signal_clear_pending_bit(t, leader, sig);
    t->signals.synchronous &= ~bit;

    uintptr_t saved_sp = arch_trap_frame_user_sp(&t->signals.saved_frame);
    uintptr_t handler_sp = saved_sp;
    if (signal_altstack_enabled(&t->signals)
        && !signal_is_on_altstack(&t->signals, saved_sp)) {
        handler_sp = (uintptr_t)((t->signals.altstack_sp
            + t->signals.altstack_size) & ~0xFULL);
        t->signals.on_altstack = 1;
    }

    // Forge new frame to enter signal handler
    arch_trap_frame_init_signal(
        frame, (uintptr_t)handler, sig, USER_SIGTRAMP_BASE, handler_sp);

    return (uint64_t)frame;
}

int signal_prepare_user_frame(TrapFrame* frame, NevaThread* thread) {
    if (!frame || !thread || !thread->address_space
        || !arch_trap_frame_is_user(frame)) {
        return 0;
    }

    NevaThread* leader = thread_process_leader(thread);
    uint64_t synchronous = thread->signals.pending
        & thread->signals.synchronous;
    int sig = lowest_signal(synchronous);
    if (sig > 0) {
        uint64_t bit = 1ULL << (unsigned int)sig;
        sighandler_t handler = leader->signals.handlers[sig];
        if (thread->signals.in_signal
            || (thread->signals.blocked & bit) != 0ULL
            || handler == SIG_DFL || handler == SIG_IGN) {
            thread->signals.pending &= ~bit;
            thread->signals.synchronous &= ~bit;
            return sig;
        }
        thread->signals.synchronous &= ~bit;
        (void)signal_deliver(frame, sig, thread);
        // Neva's legacy handler-return extension skips one instruction.
        // Portable fault handlers must escape or terminate instead of relying
        // on this (in particular for invalid PC/SP faults).
        arch_trap_frame_advance_pc(&thread->signals.saved_frame);
        return 0;
    }

    for (;;) {
        sig = signal_check_pending(thread);
        if (sig <= 0) return 0;
        if ((leader->signals.handlers[sig] == SIG_DFL
                && (sig == SIGTSTP || sig == SIGTTIN || sig == SIGTTOU)
                && __atomic_load_n(&leader->service_group_orphaned, __ATOMIC_ACQUIRE))
            || leader->signals.handlers[sig] == SIG_IGN
            || (leader->signals.handlers[sig] == SIG_DFL
                && (sig == SIGCHLD || sig == SIGCONT || sig == SIGWINCH))) {
            signal_clear_pending_bit(thread, leader, sig);
            continue;
        }
        break;
    }
    if (leader->signals.handlers[sig] == SIG_DFL) {
        if (sig == SIGSTOP || sig == SIGTSTP || sig == SIGTTIN || sig == SIGTTOU) {
            return -sig;
        }
        signal_clear_pending_bit(thread, leader, sig);
        return sig;
    }
    (void)signal_deliver(frame, sig, thread);
    return 0;
}

[[noreturn]] extern void restore_context_and_eret(uint64_t sp);

[[gnu::noinline, gnu::cold]] static uint64_t signal_prepare_user_return_slow(
    TrapFrame* frame, int* switched_out) {
    *switched_out = 0;
    uint64_t flags = scheduler_signal_state_lock();
    NevaThread* current = scheduler_current_thread();
    if (current && arch_trap_frame_is_user(frame)
        && current->state == THREAD_STOPPED) {
        scheduler_signal_state_unlock(flags);
        scheduler_complete_handoff();
        *switched_out = 1;
        return scheduler_switch((uint64_t)(uintptr_t)frame);
    }
    int fatal_signal = signal_prepare_user_frame(frame, current);
    scheduler_signal_state_unlock(flags);
    if (fatal_signal < 0) {
        // A mask change (including sigsuspend) can expose a pending stop.
        // Stop it through the scheduler; it is never a default-fatal signal.
        int stop_res = scheduler_signal_thread(current, -fatal_signal);
        if (current->signals.suspended_mask) {
            (void)scheduler_signal_suspend(current, current->signals.blocked, frame);
        }
        scheduler_complete_handoff();
        uint64_t next_sp = scheduler_switch((uint64_t)(uintptr_t)frame);
        if (stop_res == 0 || next_sp != (uint64_t)(uintptr_t)frame
            || scheduler_current_thread() != current) {
            *switched_out = 1;
        }
        return next_sp;
    }
    if (fatal_signal > 0) {
        scheduler_current_thread()->exit_signal = (uint32_t)fatal_signal;
        scheduler_return_safe_point();
        scheduler_kill_current(128 + fatal_signal);
    }
    return (uint64_t)(uintptr_t)frame;
}

__attribute__((used)) uint64_t signal_prepare_user_return(TrapFrame* frame) {
    int on_retired_stack = 0;
    for (;;) {
        if (!frame || !arch_trap_frame_is_user(frame)) {
            return (uint64_t)(uintptr_t)frame;
        }
        NevaThread* current = scheduler_current_thread();
        if (!current) return (uint64_t)(uintptr_t)frame;
        uint8_t staged = __atomic_load_n(&current->ipc_reply_staged, __ATOMIC_ACQUIRE);
        if (__builtin_expect(staged != 0U, 0)) {
            __atomic_store_n(&current->ipc_reply_staged, 0U, __ATOMIC_RELAXED);
            if (staged > NEVA_IPC_REPLY_STAGED_MAX) {
                staged = NEVA_IPC_REPLY_STAGED_MAX;
            }
            for (uint8_t i = 0; i < staged; i++) {
                frame->x[i] = current->ipc_reply_x[i];
            }
        }
        if (__builtin_expect(
                current->service_recv_resume_handle != NEVA_INVALID_HANDLE, 0)) {
            service_syscall_recv_resume(frame, current);
        }
        if (__builtin_expect(
                current->waitset_resume_handle != NEVA_INVALID_HANDLE, 0)) {
            waitset_syscall_wait_resume(frame, current);
        }
        service_process_refresh_job_control(current);
        NevaThread* leader = thread_process_leader(current);
        uint64_t pending = __atomic_load_n(&current->signals.pending, __ATOMIC_ACQUIRE)
            | __atomic_load_n(&leader->signals.process_pending, __ATOMIC_ACQUIRE);
        if (__builtin_expect(
                pending == 0ULL
                && __atomic_load_n(&current->state, __ATOMIC_ACQUIRE) != THREAD_STOPPED,
                1)) {
            return (uint64_t)(uintptr_t)frame;
        }
        if (on_retired_stack) {
            // A prior stop-switch already retired the previous thread while
            // this CPU's stack pointer is still on its kernel stack. Pivot
            // onto the incoming thread's kernel stack before running the slow
            // path (which may release the retired thread's on_cpu pin).
            restore_context_and_eret((uint64_t)(uintptr_t)frame);
        }
        int switched = 0;
        uint64_t next_sp = signal_prepare_user_return_slow(frame, &switched);
        if (!switched) {
            return next_sp;
        }
        if (next_sp != (uint64_t)(uintptr_t)frame
            || scheduler_current_thread() != current) {
            on_retired_stack = 1;
        }
        frame = (TrapFrame*)(uintptr_t)next_sp;
    }
}
