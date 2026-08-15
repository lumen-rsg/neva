//
// Signal delivery for Neva OS
//
// Implements signal pending check and delivery by forging trap frames.
//

#include "signal.h"
#include "signal_runtime.h"
#include "thread.h"
#include "mmu.h"
#include "debug.h"
#include <stdint.h>
#include <stddef.h>

// Check if a signal is pending and not blocked.
// Returns the lowest pending signal number, or 0 if none.
int signal_check_pending(NevaThread* t) {
    if (!t || !t->address_space) return 0;
    if (t->signals.in_signal) return 0;  // No nested signals

    uint32_t deliverable = t->signals.pending & ~t->signals.blocked;
    if (deliverable == 0) return 0;

    for (int sig = 1; sig < NSIG; sig++) {
        if (deliverable & (1U << sig)) {
            return sig;
        }
    }
    return 0;
}

// Deliver a signal by modifying the trap frame.
// Saves the current frame, forges a new one to enter the signal handler.
uint64_t signal_deliver(TrapFrame* frame, int sig, NevaThread* t) {
    sighandler_t handler = t->signals.handlers[sig];

    if (handler == SIG_IGN) {
        t->signals.pending &= ~(1U << sig);
        t->signals.synchronous &= ~(1U << sig);
        return (uint64_t)frame;
    }

    if (handler == SIG_DFL) {
        // Default action: terminate (handled by caller via scheduler_kill_current)
        return (uint64_t)frame;
    }

    // Save the current trap frame for sigreturn
    uint8_t* dst = (uint8_t*)&t->signals.saved_frame;
    const uint8_t* src = (const uint8_t*)frame;
    for (size_t i = 0; i < sizeof(TrapFrame); i++) {
        dst[i] = src[i];
    }
    fp_context_save(&t->signals.saved_fp_state);

    t->signals.in_signal = 1;
    t->signals.pending &= ~(1U << sig);
    t->signals.synchronous &= ~(1U << sig);

    // Forge new frame to enter signal handler
    uint8_t* fp = (uint8_t*)frame;
    for (size_t i = 0; i < sizeof(TrapFrame); i++) fp[i] = 0;

    frame->elr_el1 = (uintptr_t)handler;           // Enter handler
    frame->x[0] = (uint64_t)sig;                    // Argument: signal number
    frame->lr = USER_SIGTRAMP_BASE;                  // Return to trampoline → sigreturn
    frame->sp_el0 = t->signals.saved_frame.sp_el0;  // Keep same stack
    frame->spsr_el1 = 0x340;                         // EL0t, IRQ unmasked

    return (uint64_t)frame;
}

static int lowest_signal(uint32_t pending) {
    for (int sig = 1; sig < NSIG; sig++) {
        if ((pending & (1U << sig)) != 0) return sig;
    }
    return 0;
}

int signal_prepare_user_frame(TrapFrame* frame, NevaThread* thread) {
    if (!frame || !thread || !thread->address_space
        || (frame->spsr_el1 & 0xFU) != 0) {
        return 0;
    }

    uint32_t synchronous = thread->signals.pending
        & thread->signals.synchronous;
    int sig = lowest_signal(synchronous);
    if (sig > 0) {
        uint32_t bit = 1U << sig;
        sighandler_t handler = thread->signals.handlers[sig];
        if (thread->signals.in_signal
            || (thread->signals.blocked & bit) != 0
            || handler == SIG_DFL || handler == SIG_IGN) {
            thread->signals.pending &= ~bit;
            thread->signals.synchronous &= ~bit;
            return sig;
        }
        thread->signals.synchronous &= ~bit;
        (void)signal_deliver(frame, sig, thread);
        // This signal completes a failed synchronous memory access. Returning
        // to the same instruction after sigreturn would recreate the fault.
        thread->signals.saved_frame.elr_el1 += 4;
        return 0;
    }

    sig = signal_check_pending(thread);
    if (sig <= 0) return 0;
    if (thread->signals.handlers[sig] == SIG_DFL
        && (sig == SIGCHLD || sig == SIGCONT)) {
        thread->signals.pending &= ~(1U << sig);
        return 0;
    }
    if (thread->signals.handlers[sig] == SIG_DFL) {
        thread->signals.pending &= ~(1U << sig);
        return sig;
    }
    (void)signal_deliver(frame, sig, thread);
    return 0;
}

uint64_t signal_prepare_user_return(TrapFrame* frame) {
    int fatal_signal = signal_prepare_user_frame(
        frame, scheduler_current_thread());
    if (fatal_signal > 0) {
        scheduler_return_safe_point();
        scheduler_kill_current(128 + fatal_signal);
    }
    return (uint64_t)frame;
}
