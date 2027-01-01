#pragma once

#include "thread.h"

// Prepare one exact saved frame for return to EL0. A positive result is a
// default-fatal signal that the caller must terminate instead of returning.
// A negative result is a default stop to apply through the scheduler.
int signal_prepare_user_frame(TrapFrame* frame, NevaThread* thread);
uint64_t signal_prepare_user_return(TrapFrame* frame);
uint64_t scheduler_signal_state_lock(void);
void scheduler_signal_state_unlock(uint64_t flags);
// Caller holds the scheduler signal-state lock; no side effects.
int signal_generation_suppressed(const SignalState* state, int sig);

static inline int signal_altstack_enabled(const SignalState* state) {
    return state && state->altstack_sp != 0ULL
        && state->altstack_size >= NEVA_MINSIGSTKSZ
        && (state->altstack_flags & NEVA_SS_DISABLE) == 0U;
}

static inline int signal_is_on_altstack(const SignalState* state,
                                        uintptr_t user_sp) {
    if (!signal_altstack_enabled(state)) return 0;
    if (state->on_altstack) return 1;
    uint64_t sp64 = (uint64_t)user_sp;
    return sp64 > state->altstack_sp
        && sp64 <= state->altstack_sp + state->altstack_size;
}

[[gnu::noinline]] void trap_sys_tgkill(TrapFrame* frame);
[[gnu::noinline]] void trap_sys_signal_pending(TrapFrame* frame);
[[gnu::noinline]] void trap_sys_signal_altstack(TrapFrame* frame);
