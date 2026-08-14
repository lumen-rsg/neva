#pragma once

#include "thread.h"

// Prepare one exact saved frame for return to EL0. A positive result is a
// default-fatal signal that the caller must terminate instead of returning.
int signal_prepare_user_frame(TrapFrame* frame, NevaThread* thread);
uint64_t signal_prepare_user_return(TrapFrame* frame);
