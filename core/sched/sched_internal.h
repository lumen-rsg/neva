#ifndef NEVA_CORE_SCHED_INTERNAL_H
#define NEVA_CORE_SCHED_INTERNAL_H

#include "thread.h"
#include "spinlock.h"
#include "pager_request.h"
#include <stdint.h>

#define SCHED_MAX_THREADS NEVA_MAX_THREADS
#define SCHED_PAGER_WAITERS_MAX 64U

typedef struct {
    uint64_t busy_ns;
    uint64_t idle_ns;
    uint64_t last_state_ns;
    uint64_t context_switches;
} CpuSchedStats;

extern CpuSchedStats g_cpu_sched_stats[];

typedef struct {
    NevaThread* parent;
    NevaThread* child;
} DeferredWaitCompletion;

extern NevaThread* g_sched_threads[SCHED_MAX_THREADS];
extern int g_sched_thread_count;
extern SpinLock g_sched_lock;
extern volatile int g_scheduler_active;
extern uint32_t g_sched_idle_cpu_mask;
extern int g_sched_timer_cpu;
extern uint64_t g_sched_timer_deadline_ns;
extern uint64_t g_sched_next_wait_sequence;
extern NevaThread* g_sched_deadline_head;
extern NevaThread* g_sched_deadline_tail;

extern void kfree(void* ptr);
extern void kfree_thread_owned(NevaThread* owner);

typedef struct {
    NevaThread* head[THREAD_PRIORITY_COUNT];
    NevaThread* tail[THREAD_PRIORITY_COUNT];
    uint32_t    prio_mask;
    uint32_t    count;
    uint32_t    high_streak;
} CpuRunqueue;

// registry.c
int sched_pick_idle_cpu_locked(void);
int sched_pick_idle_cpu_for_thread_locked(const NevaThread* thread);
uint32_t sched_pick_idle_cpus_locked(uint32_t max_cpus);
void sched_wake_idle_cpu_if_needed(int target_cpu);
void sched_wake_idle_cpus_if_needed(uint32_t cpu_mask);
void sched_runq_enqueue_locked(NevaThread* thread);
void sched_runq_remove_locked(NevaThread* thread);
NevaThread* sched_dequeue_next_locked(uint32_t cpu_id);
void sched_make_runnable_locked(NevaThread* thread);
void sched_mark_blocked_locked(NevaThread* thread);
int sched_thread_handed_off_locked(const NevaThread* thread);
uint32_t sched_thread_owner_cpu_locked(const NevaThread* thread);
NevaThread* sched_parent_thread_locked(const NevaThread* child);
int sched_parent_alive_locked(const NevaThread* thread);

// wait.c
void sched_wait_reset_locked(NevaThread* thread);
void sched_deadline_enqueue_locked(NevaThread* thread);
void sched_deadline_unlink_locked(NevaThread* thread);
void sched_arm_running_timer_locked(uint32_t cpu_id);
void sched_arm_idle_timer_locked(uint32_t cpu_id);
int sched_timer_wake_target_locked(uint64_t new_deadline_ns);
PagerRequestWaiter* sched_wait_cancel_locked(NevaThread* thread,
                                             NevaStatus status,
                                             int make_runnable);
void sched_finish_pager_wait_cancel(PagerRequestWaiter* waiter);

// futex.c
void sched_futex_unlink_locked(NevaThread* thread);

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
void sched_reap_deferred(void);

#endif
