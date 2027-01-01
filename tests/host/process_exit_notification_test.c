// White-box coverage of the real reaper notification helper and Process RPC
// signal/TID-vs-TGID handling. Section GC keeps unrelated service runtime
// dependencies out of this focused host executable.
#include "../../core/proc/process/object.c"
#include "../../core/proc/process/rpc.c"

#include <assert.h>
#include <stdio.h>

static NevaProcessObject g_process;
static NevaThread g_thread;
static NevaThread g_sibling;
static NevaProcessGroup g_group;
static uint32_t g_notifications;
static uint32_t g_releases;
static int g_last_signaled_sig;
static int g_signal_calls;
static neva_handle_t g_next_handle = 10U;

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

NevaObject* object_acquire(NevaObject* object) {
    if (object) object->ref_count++;
    return object;
}

void object_release(NevaObject* object) {
    assert(object != NULL);
    assert(g_process.lock.lock == 0);
    g_releases++;
}

NevaThread* scheduler_find_by_pid(uint32_t pid) {
    if (pid == g_thread.id) return &g_thread;
    if (pid == g_sibling.id) return &g_sibling;
    return NULL;
}

void scheduler_thread_release(NevaThread* thread) { (void)thread; }

int scheduler_signal_thread(NevaThread* thread, int signal_number) {
    assert(thread == &g_thread);
    g_signal_calls++;
    g_last_signaled_sig = signal_number;
    return 0;
}

int scheduler_request_kill(uint32_t pid, int exit_code) {
    (void)pid;
    (void)exit_code;
    return 0;
}

int scheduler_resume_thread(uint32_t pid) {
    (void)pid;
    return 0;
}

NevaProcessGroup* proc_group_pin(NevaProcessObject* process) {
    if (process == &g_process) {
        return (NevaProcessGroup*)object_acquire(&g_group.base);
    }
    return NULL;
}

uint64_t proc_change_group(NevaProcessObject* process,
                           const NevaMessage* message, int new_session) {
    (void)process;
    (void)message;
    (void)new_session;
    return (uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED;
}

int process_may_inspect(const NevaThread* caller, const NevaThread* target) {
    (void)caller;
    (void)target;
    return 1;
}

neva_handle_t process_handle_register(NevaThread* caller, NevaObject* object,
                                      uint32_t rights) {
    (void)caller;
    (void)object;
    (void)rights;
    return g_next_handle++;
}

int copy_to_rpc(const NevaMessage* msg, uintptr_t dst, const void* src,
                size_t len) {
    (void)msg;
    (void)dst;
    (void)src;
    (void)len;
    return 0;
}

NevaEvent* event_create(uint64_t initial, uint64_t max_count) {
    (void)initial;
    (void)max_count;
    return NULL;
}

int main(void) {
    NevaEvent state = { 0 };
    NevaEvent waiters[PROCESS_EXIT_WAITER_MAX] = { 0 };
    g_process.process_id = 42;
    g_process.generation = 7;
    g_process.state_event = &state;
    g_thread.id = 42;
    g_thread.tgid = 42;
    g_thread.service_process = &g_process;
    g_thread.service_process_generation = 7;
    g_sibling.id = 43;
    g_sibling.tgid = 42;
    g_sibling.thread_group_leader = &g_thread;
    g_group.leader_process_id = 42;
    g_group.session_leader_process_id = 42;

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

    // Verify PROCESS_RPC_SIGNAL accepts SIGWINCH(28) and RT signals 33/34/63
    // and rejects >= NEVA_SIGNAL_COUNT(64).
    const uint64_t allowed_sigs[] = { SIGWINCH, 33ULL, 34ULL, SIGRTMAX };
    for (size_t i = 0; i < sizeof(allowed_sigs) / sizeof(allowed_sigs[0]); i++) {
        NevaMessage sig_msg = {
            .method = PROCESS_RPC_SIGNAL,
            .arg0 = allowed_sigs[i],
            .caller = &g_sibling,
        };
        assert((NevaStatus)(int64_t)proc_object_rpc(&g_process.base, &sig_msg)
               == NEVA_STATUS_OK);
        assert(g_last_signaled_sig == (int)allowed_sigs[i]);
    }
    assert(g_signal_calls == 4);
    NevaMessage bad_sig_msg = {
        .method = PROCESS_RPC_SIGNAL,
        .arg0 = 64ULL,
        .caller = &g_sibling,
    };
    assert((NevaStatus)(int64_t)proc_object_rpc(&g_process.base, &bad_sig_msg)
           == NEVA_STATUS_INVALID_ARGUMENT);

    // Verify non-leader sibling thread passes TID-vs-TGID check on DUP_GROUP & GETPGID.
    NevaMessage dup_grp = {
        .method = PROCESS_RPC_DUP_GROUP,
        .arg0 = 0ULL,
        .caller = &g_sibling,
    };
    uint64_t grp_handle = proc_object_rpc(&g_process.base, &dup_grp);
    assert(grp_handle >= 10U);
    NevaMessage getpgid = {
        .method = PROCESS_RPC_GETPGID,
        .arg0 = 43ULL, // sibling TID resolves via thread_process_leader()
        .caller = &g_sibling,
    };
    assert(proc_object_rpc(&g_process.base, &getpgid) == 42ULL);

    puts("Process exit notification lock-order regression: PASS");
    return 0;
}
