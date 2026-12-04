// White-box coverage of the real reaper notification helper. Section GC keeps
// unrelated service runtime dependencies out of this focused host executable.
#include "../../core/proc/process/object.c"

#include <assert.h>
#include <stdio.h>

static NevaProcessObject g_process;
static NevaThread g_thread;
static uint32_t g_notifications;
static uint32_t g_releases;

uint64_t spinlock_acquire_irqsave(SpinLock* lock) {
    assert(lock->lock == 0);
    lock->lock = 1;
    return 0;
}

void spinlock_release(SpinLock* lock) {
    assert(lock->lock == 1);
    lock->lock = 0;
}

void spinlock_irq_restore(uint64_t flags) {
    (void)flags;
}

NevaStatus event_signal(NevaEvent* event, uint64_t count) {
    assert(event != NULL && count == 1);
    // Model a concurrent capability wait holding the scheduler lock. It must
    // be able to acquire the Process lock before event_signal needs scheduler.
    assert(service_process_wait_matches(&g_thread, NEVA_OBJECT_PROCESS, 42, 7));
    assert(g_process.exit_waiter_count == 0);
    g_notifications++;
    return NEVA_STATUS_OK;
}

void object_release(NevaObject* object) {
    assert(object != NULL);
    assert(g_process.lock.lock == 0);
    g_releases++;
}

int main(void) {
    NevaEvent state = { 0 };
    NevaEvent waiters[PROCESS_EXIT_WAITER_MAX] = { 0 };
    g_process.process_id = 42;
    g_process.generation = 7;
    g_process.state_event = &state;
    g_thread.service_process = &g_process;
    process_notify_exit(&g_process);
    assert(g_notifications == 1 && g_releases == 0);

    for (uint32_t i = 0; i < PROCESS_EXIT_WAITER_MAX; i++) {
        g_process.exit_waiters[i] = &waiters[i];
    }
    g_process.exit_waiter_count = PROCESS_EXIT_WAITER_MAX;
    process_notify_exit(&g_process);
    assert(g_notifications == PROCESS_EXIT_WAITER_MAX + 2);
    assert(g_releases == PROCESS_EXIT_WAITER_MAX);
    for (uint32_t i = 0; i < PROCESS_EXIT_WAITER_MAX; i++) {
        assert(g_process.exit_waiters[i] == NULL);
    }
    puts("Process exit notification lock-order regression: PASS");
    return 0;
}
