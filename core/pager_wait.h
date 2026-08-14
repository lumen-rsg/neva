#pragma once

#include "pager.h"

struct NevaThread;
struct PagerRequestWaiter;

// These state transitions require the scheduler lock. The scheduler owns one
// waiter reference while BLOCK_REASON_PAGER is installed.
NevaStatus pager_wait_state_begin(struct PagerRequestWaiter* waiter);
// Returns the waiter with its former SchedulerWaitRecord reference transferred
// to the caller, which must finish deferred cancellation exactly once.
struct PagerRequestWaiter* pager_wait_state_cancel(
    struct NevaThread* thread, int make_runnable);
NevaStatus pager_wait_state_complete(struct PagerRequestWaiter* waiter,
                                     NevaStatus terminal_status);
