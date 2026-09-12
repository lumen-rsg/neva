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
