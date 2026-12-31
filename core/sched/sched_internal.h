#ifndef NEVA_CORE_SCHED_INTERNAL_H
#define NEVA_CORE_SCHED_INTERNAL_H

#include "thread.h"
#include "cpulocal.h"
#include "spinlock.h"
#include "pager_request.h"
#include <stdint.h>

#define SCHED_MAX_THREADS NEVA_MAX_THREADS
#define SCHED_PAGER_WAITERS_MAX 64U

// Strict lock hierarchy (outer -> inner):
//   0: g_ipc_rendezvous_lock (external; IPC rendezvous & death teardown only)
//   1: g_sched_lock          (thread registry, child_wait, signal, kill, reap)
//   2: g_event_lock / FutexBucket.lock (ascending bucket index if 2 buckets)
//   3: thread->state_lock    (per-thread state, wait record, rq membership)
//   4: CpuRunqueue.lock      (per-CPU runqueue; never hold two rq locks)
//   5: CpuTimerHeap.lock     (per-CPU min-heap; leaf lock)

typedef struct {
    _Alignas(64) uint64_t busy_ns;
    uint64_t idle_ns;
    uint64_t last_state_ns;
    uint64_t context_switches;
} CpuSchedStats;

_Static_assert(sizeof(CpuSchedStats) == 64U, "CpuSchedStats must occupy one cacheline");

typedef struct {
    _Alignas(64) SpinLock lock;
} SchedAlignedLock;

_Static_assert(sizeof(SchedAlignedLock) == 64U, "SchedAlignedLock must occupy one cacheline");

typedef struct {
    _Alignas(64) SpinLock lock;
    NevaThread* head[THREAD_PRIORITY_COUNT];
    NevaThread* tail[THREAD_PRIORITY_COUNT];
    uint32_t    prio_mask;
    uint32_t    count;
    uint32_t    high_streak;
    uint64_t    last_steal_ns;
} CpuRunqueue;

_Static_assert((sizeof(CpuRunqueue) % 64U) == 0U, "CpuRunqueue must be cacheline-sized");

typedef struct {
    NevaThread* parent;
    NevaThread* child;
} DeferredWaitCompletion;

extern CpuSchedStats g_cpu_sched_stats[MAX_CPUS];
extern NevaThread* g_sched_threads[SCHED_MAX_THREADS];
extern int g_sched_thread_count;
extern SchedAlignedLock g_sched_lock_line;
extern SchedAlignedLock g_event_lock_line;
#define g_sched_lock (g_sched_lock_line.lock)
#define g_event_lock (g_event_lock_line.lock)

extern volatile int g_scheduler_active;
extern uint64_t g_sched_next_wait_sequence;

extern void* kmalloc(size_t size);
extern void kfree(void* ptr);
extern void kfree_thread_owned(NevaThread* owner);

// registry.c — runqueues, idle CPU mask, PID hash, thread lifecycle
uint32_t sched_cpu_count_clamped(void);
void sched_cpu_mark_busy(uint32_t cpu_id);
void sched_cpu_mark_idle(uint32_t cpu_id);
int sched_pick_idle_cpu(void);
int sched_pick_idle_cpu_for_thread(const NevaThread* thread);
uint32_t sched_pick_idle_cpus(uint32_t max_cpus);
void sched_wake_idle_cpu_if_needed(int target_cpu);
void sched_wake_idle_cpus_if_needed(uint32_t cpu_mask);

uint32_t sched_local_runq_count(uint32_t cpu_id);
int sched_any_runq_nonempty(void);
void sched_runq_enqueue_state_locked(NevaThread* thread, uint64_t now_ns);
void sched_runq_remove_state_locked(NevaThread* thread);
NevaThread* sched_dequeue_and_activate(uint32_t cpu_id, int has_local_runnable,
                                       uint64_t now_ns, CpuLocal* cl);
void sched_make_runnable_state_locked(NevaThread* thread, uint64_t now_ns);
void sched_mark_blocked_state_locked(NevaThread* thread);

int sched_thread_handed_off(const NevaThread* thread);
uint32_t sched_thread_owner_cpu(const NevaThread* thread);
NevaThread* sched_lookup_pid_locked(uint32_t pid);
NevaThread* sched_parent_thread_locked(const NevaThread* child);
int sched_parent_alive_locked(const NevaThread* thread);
void sched_registry_remove_slot_locked(NevaThread* thread);
uint32_t sched_live_thread_count(void);
void sched_thread_pin_ref(NevaThread* thread);
void sched_thread_unpin_ref(NevaThread* thread);

// wait.c — per-CPU min-heap timers and wait cancellation
void sched_wait_reset_state_locked(NevaThread* thread);
void sched_deadline_enqueue_state_locked(NevaThread* thread);
void sched_deadline_unlink_state_locked(NevaThread* thread);
void sched_arm_running_timer(uint32_t cpu_id, uint64_t now_ns, int allow_skip_tick);
void sched_arm_idle_timer(uint32_t cpu_id);
PagerRequestWaiter* sched_wait_cancel_sched_locked(NevaThread* thread,
                                                   NevaStatus status,
                                                   int make_runnable);
void sched_finish_pager_wait_cancel(PagerRequestWaiter* waiter);

// futex.c
void sched_futex_unlink_bucket_locked(NevaThread* thread);
int sched_futex_cancel_waiter(NevaThread* thread, NevaStatus status,
                              int make_runnable, uint64_t expected_deadline_ns);

// event.c
void sched_event_any_unlink_locked(NevaThread* thread);
int sched_event_cancel_waiter_event_locked(NevaThread* thread, NevaStatus status,
                                           int make_runnable,
                                           uint64_t expected_deadline_ns);

// signal.c
int sched_deliverable_signal_locked(const NevaThread* thread);
void sched_notify_sigchld_locked(NevaThread* child);
NevaStatus sched_apply_job_signal_locked(NevaThread* thread, int signal_number,
                                         int capacity_checked, int* changed_out);

// child_wait.c
void sched_complete_parent_wait_locked(NevaThread* child,
                                       DeferredWaitCompletion* completion);
void sched_complete_parent_nonterminal_wait_locked(NevaThread* child);
int sched_transition_report_capacity_locked(const NevaThread* thread);
void sched_enqueue_transition_report_locked(NevaThread* thread, uint32_t kind,
                                            int32_t status, uint64_t sequence);

// reap.c
PagerRequestWaiter* sched_stop_thread_locked(NevaThread* thread, int exit_code);
void sched_reap_enqueue_locked(NevaThread* thread);
void sched_reap_remove_locked(NevaThread* thread);
uint32_t sched_reap_pending_count(void);
void sched_wake_kreaper(void);
int sched_reap_one_sync(NevaThread* match_parent);
void sched_reap_deferred(void);

#endif
