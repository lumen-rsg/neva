#pragma once
#include "mmu.h"
#include "object.h"
#include "handle.h"
#include "fp_context.h"
#include "job_control.h"
#include "signal.h"
#include "shm.h"
#include "spinlock.h"
#include "arch/trap_frame.h"
#include <stdint.h>

// Thread lifecycle states
typedef enum {
    THREAD_READY,    // Runnable, waiting for CPU time
    THREAD_RUNNING,  // Currently executing
    THREAD_BLOCKED,  // Waiting for an event (future: I/O, sleep)
    THREAD_STOPPED,  // Job-control stop; wait source remains authoritative
    THREAD_DYING,    // Remote death requested; owning CPU must stop it
    THREAD_ZOMBIE,   // Stopped; exit status retained for parent wait
    THREAD_REAPABLE, // Parent collected status or process is orphaned
} ThreadState;

#define THREAD_CPU_NONE UINT32_MAX
#define NEVA_MAX_THREADS 1024

// Thread priority levels
typedef enum {
    THREAD_PRIORITY_HIGH = 0,  // Kernel services, drivers
    THREAD_PRIORITY_LOW  = 1,  // User applications
    THREAD_PRIORITY_COUNT      // Number of priority levels
} ThreadPriority;

// TrapFrame is defined by ports/arch/trap_frame.h.

// Per-thread signal state
typedef struct {
    sighandler_t handlers[NSIG];     // Registered handlers
    uint32_t     pending;            // Bitmask of pending signals
    uint32_t     blocked;            // Bitmask of blocked signals
    uint32_t     synchronous;        // Pending faults tied to the saved EL0 frame
    uint32_t     handler_masks[NSIG];
    uint32_t     saved_mask;
    uint32_t     suspend_mask;
    uint64_t     delivery_epoch;
    int          suspended_mask;
    TrapFrame    saved_frame;        // Saved frame for sigreturn
    NevaFpState  saved_fp_state;     // Interrupted FP/SIMD state for sigreturn
    int          in_signal;          // 1 = currently in signal handler
} SignalState;

// IPC blocking reasons (used when state == THREAD_BLOCKED)
#define IPC_NONE      0
#define IPC_CALLING   1   // Blocked waiting for target to RECV + REPLY
#define IPC_RECEIVING 2   // Blocked waiting for any sender to CALL
#define IPC_ASYNC_WAITING 3  // Blocked in IPC_WAIT for async reply

// Async IPC slot state
#define IPC_ASYNC_SLOTS 4

typedef struct AsyncIpcSlot {
    uint32_t    target_pid;      // 0 = slot free
    NevaMessage msg;
    neva_handle_t transfer_handle;
    uintptr_t   buf_paddr;       // Data buffer physical page (0 = none)
    uint32_t    buf_len;         // Data buffer length
    uint64_t    retval;          // Filled when reply arrives
    uint8_t     completed;       // 1 = reply received, not yet collected
} AsyncIpcSlot;

typedef enum {
    BLOCK_REASON_NONE = 0,
    BLOCK_REASON_SLEEP,
    BLOCK_REASON_IPC_CALL,
    BLOCK_REASON_IPC_RECEIVE,
    BLOCK_REASON_IPC_ASYNC,
    BLOCK_REASON_EVENT,
    BLOCK_REASON_EVENT_ANY,
    BLOCK_REASON_CHILD,
    BLOCK_REASON_PAGER,
    BLOCK_REASON_SIGNAL,
    BLOCK_REASON_FUTEX,
} BlockReason;

struct NevaEvent;
struct NevaThread;
struct NevaProcessObject;
struct NevaServiceDomain;
struct PagerRequestWaiter;

typedef struct EventAnyWaiter {
    struct NevaEvent* event;
    struct NevaThread* thread;
    struct EventAnyWaiter* prev;
    struct EventAnyWaiter* next;
    uint64_t orig_mask;
    uint32_t orig_index;
} EventAnyWaiter;

typedef struct {
    BlockReason reason;
    void* source;
    struct NevaThread* queue_previous;
    struct NevaThread* queue_next;
    struct NevaThread* deadline_previous;
    struct NevaThread* deadline_next;
    uint64_t deadline_ns;
    uint32_t deadline_heap_slot;   // 0 = not queued, else 1-based min-heap index
    uint32_t deadline_cpu;         // Owning CPU timer heap when deadline_heap_slot != 0
    uint32_t child_selector;
    uint32_t child_options;
    uint32_t child_selector_type;
    uint32_t child_selector_generation;
    uint64_t child_selector_id;
    void* futex_key_space;
    uintptr_t futex_key_addr;
} SchedulerWaitRecord;

typedef struct {
    uint64_t order;
    uint64_t sequence;
    uint32_t process_generation;
    uint32_t kind;
    int32_t status;
    uint32_t reserved;
} ChildStateReport;

// A Thread is a NevaObject!
typedef struct NevaThread {
    NevaObject base;

    // Hot trap / context-switch / runqueue fields packed into leading cache lines.
    uint64_t kernel_sp;          // Saved SP when thread is suspended
    AddressSpace* address_space; // NULL = kernel thread, non-NULL = user process
    uint64_t tls_base;           // Per-thread TLS base (TPIDR_EL0 on AArch64)
    uint32_t id;
    uint32_t tgid;
    uint32_t parent_pid;         // 0 = kernel-spawned
    ThreadState state;
    ThreadPriority priority;
    SpinLock state_lock;         // Per-thread lock for state/wait/runqueue transitions
    uint8_t  on_cpu;
    uint8_t  rq_queued;
    uint8_t  rq_prio;
    uint8_t  reap_queued;
    uint32_t running_cpu;
    uint32_t last_cpu;
    uint32_t rq_cpu;
    uint32_t cpu_affinity_mask;
    int32_t  sched_index;
    uint32_t lifecycle_refs;
    neva_handle_t service_recv_resume_handle;
    neva_handle_t waitset_resume_handle;
#define NEVA_IPC_REPLY_STAGED_MAX 6U
    uint8_t  ipc_reply_staged;   // Wave 2 staged reply/recv register delivery count
    uint64_t ipc_reply_x[NEVA_IPC_REPLY_STAGED_MAX]; // Staged x0..x5 registers

    struct NevaThread* rq_prev;
    struct NevaThread* rq_next;
    uint64_t rq_enqueued_ns;
    uint64_t last_migrated_ns;
    uint64_t cpu_time_ns;
    struct NevaThread* thread_group_leader;
    HandleEntry* handles;        // Per-process handle table (NULL = use global)
    uint32_t handle_count;       // Next free slot in handles[]
    int32_t exit_code;            // Exit code (set by sys_exit, read by sys_wait)
    uint32_t exit_signal;         // Zero for ordinary exit, otherwise the fatal signal.
    struct NevaThread* pid_hash_next; // Intrusive chain for O(1) PID lookup
    struct NevaThread* reap_next;     // Intrusive chain for deferred kreaper queue

    uintptr_t brk_floor;         // Immutable initial process break
    uintptr_t brk_base;          // Current process break (legacy field name)
    uintptr_t brk_limit;         // Maximum brk address (resource limit)
    void* k_stack;               // Kernel stack pointer (for cleanup on exit)

    // IPC state (cross-process message passing)
    uint32_t ipc_peer;           // PID of IPC partner (0 = none)
    NevaMessage ipc_msg;         // Message being transferred
    neva_handle_t ipc_transfer_handle; // Handle to transfer (0 = none)
    uint64_t ipc_retval;         // Reply value set by REPLY
    uint8_t ipc_state;           // IPC_NONE, IPC_CALLING, IPC_RECEIVING
    uint8_t ipc_recv_async;      // 1 = last RECV was from an async sender
    uintptr_t ipc_buf_paddr;     // Physical page holding buffer data (0 = none)
    uint32_t  ipc_buf_len;       // Actual data length in buffer
    uintptr_t ipc_buf_caller_va; // Caller's original VA for buffer copy-back (0 = none)
    uintptr_t ipc_window_paddr;  // Receiver mapping at USER_IPCBUF_BASE (non-owning)
    uint32_t  ipc_window_len;    // Length exposed through the receive window

    // Async IPC (Phase 2: non-blocking send)
    AsyncIpcSlot async_slots[IPC_ASYNC_SLOTS];
    uint8_t     async_count;     // Number of in-use async slots
    uint8_t     ipc_wait_slot;   // Slot being waited on in IPC_WAIT (0xFF = any)

    // Exactly one scheduler-owned blocking source may be active at a time.
    SchedulerWaitRecord wait;
    EventAnyWaiter event_any_waiters[NEVA_EVENT_WAIT_ANY_MAX];
    uint32_t event_any_count;
    uint8_t  event_any_want_ext;
    uintptr_t waitset_resume_out_va;
    uint32_t  waitset_resume_max_items;

    // Per-thread memory ownership tracking
    void* owned_allocs;          // Validated intrusive list head (BlockHeader*, opaque here)

    // User identity (POSIX-like credentials)
    uint16_t uid;               // Real UID (0 = root)
    uint16_t gid;               // Real GID (0 = root group)
    uint16_t euid;              // Effective UID (used for permission checks)
    uint16_t egid;              // Effective GID (used for permission checks)
    uint16_t suid;              // Saved UID (for restoring after setuid)
    uint16_t sgid;              // Saved GID (for restoring after setgid)
    uint16_t groups[16];        // Supplementary groups
    uint8_t  ngroups;           // Number of supplementary groups (max 16)
    uint8_t capability_sandboxed; // No ambient nameserver acquisition.

    // Signal handling
    SignalState signals;         // Signal state (handlers, pending, saved frame)

    // Eagerly switched FP/Advanced SIMD registers plus FPCR and FPSR.
    NevaFpState fp_state;

    // Shared memory mapping tracking
    ShmMapping shm_mappings[SHM_MAX_MAPPINGS]; // Active SHM mappings

    // At most one fault frame is wired into a pager thread at a time. The
    // retained object reference survives closure of the transferred handle.
    struct {
        NevaObject* object;
        uintptr_t vaddr;
        uint64_t owner_id;
    } pager_grant_mapping;

#define NEVA_THREAD_DEVICE_MAPPING_MAX 32U

    // Typed MMIO/DMA views. The object reference in each live slot owns the
    // physical resource until explicit unmap, exec, or process teardown.
    struct {
        NevaObject* object;
        uintptr_t vaddr;
        uint32_t page_count;
        uint64_t owner_id;
    } device_mappings[NEVA_THREAD_DEVICE_MAPPING_MAX];
    uint8_t device_mapping_count;

    // Scheduler-owned lifecycle metadata.
    uint8_t  resources_released;
    uint8_t  reap_requested;
    uint64_t wait_sequence;
    ThreadState stop_resume_state;
    uint8_t child_report_head;
    uint8_t child_report_count;
    // Reserve one report for mandatory orphan continuation after normal admission fills.
    ChildStateReport child_reports[NEVA_PROCESS_REPORT_MAX + 1U];

    // Capability-native lifecycle ownership. These are kernel-held object
    // references, never user-visible pointers or ambient PID authority.
    struct NevaProcessObject* service_process;
    uint32_t service_process_id;
    uint32_t service_process_generation;
    uint64_t service_process_group_id;
    uint32_t service_process_group_generation;
    uint8_t service_group_orphaned;
    struct NevaServiceDomain* service_domain;
    void* service_binding;
    uint64_t service_invocation_id;
    // Nonzero only while dispatching a kernel-origin pager service call.
    uint64_t service_pager_id;
    neva_handle_t intrinsic_process_handle;
    neva_handle_t service_borrowed_handles[NEVA_SERVICE_TRANSFER_MAX];
    neva_handle_t service_durable_handles[NEVA_SERVICE_TRANSFER_MAX];
#define NEVA_THREAD_ASYNC_SERVICE_SLOTS 4U
    void* service_async_ports[NEVA_THREAD_ASYNC_SERVICE_SLOTS];
    uint64_t service_async_invocations[NEVA_THREAD_ASYNC_SERVICE_SLOTS];

    // Thread-group sharing (POSIX threads). Standalone/leader threads have
    // thread_group_leader == NULL and tgid == id.
    uint32_t tg_live_threads;
    uint32_t tg_unreaped_siblings;
    uint8_t  tg_exiting;
    uint8_t  tg_leader_exited_early;
    uintptr_t clear_tid_va;

    // Lightweight per-thread telemetry for /proc and system monitors.
    char     comm[16];
    uint64_t start_time_ns;
} NevaThread;

void thread_format_comm_from_argv(char out[16], const char* argv_buf,
                                 size_t argv_len, const char* fallback);
void thread_set_comm_from_argv(NevaThread* thread, const char* argv_buf,
                               size_t argv_len, const char* fallback);

static inline NevaThread* thread_process_leader(NevaThread* thread) {
    return (thread && thread->thread_group_leader)
        ? thread->thread_group_leader : thread;
}

// Scheduler Contract
// Publishes a constructed thread, or returns -1 without taking ownership.
int scheduler_add_thread(NevaThread* thread);
int scheduler_add_thread_mode(NevaThread* thread, int start_suspended);
int scheduler_add_group_thread(NevaThread* leader, NevaThread* sibling);
// Reserve publication capacity before an all-or-nothing spawn commit. A
// successful reservation must be consumed or cancelled exactly once.
int scheduler_reserve_thread(void);
int scheduler_add_reserved_thread(NevaThread* thread, int start_suspended);
void scheduler_cancel_thread_reservation(void);
uint64_t scheduler_switch(uint64_t current_sp);
void scheduler_init_reaper(void);
[[noreturn]] void scheduler_start(void);
[[noreturn]] void scheduler_kill_current(int exit_code);
[[noreturn]] void scheduler_exit_current_thread(int exit_code);
NevaThread* scheduler_current_thread(void);
uint32_t scheduler_alloc_pid(void);
int scheduler_thread_count(void);

// Scheduler lifecycle helpers. Acquired references prevent the deferred reaper
// from freeing a thread while another subsystem owns a stable pointer.
NevaThread* scheduler_find_by_pid(uint32_t pid);
NevaStatus scheduler_thread_acquire(NevaThread* thread);
void scheduler_thread_release(NevaThread* thread);
// The selected thread is now running on its own kernel stack, so the prior
// exception-stack handoff can be retired before a fatal return signal switches.
void scheduler_return_safe_point(void);
void scheduler_complete_handoff(void);
NevaStatus scheduler_pager_wait_begin(struct PagerRequestWaiter* waiter);
NevaStatus scheduler_pager_wait_complete(struct PagerRequestWaiter* waiter,
                                         NevaStatus terminal_status);

// IPC helpers (used by trap handler)
void scheduler_unblock(NevaThread* t);
int scheduler_unblock_ipc_regs(NevaThread* thread, BlockReason expected_reason,
                               const uint64_t* regs, uint8_t count);
int scheduler_unblock_ipc_reply(NevaThread* thread, BlockReason expected_reason,
                                uint64_t x0, uint64_t x1, uint64_t x2,
                                uint8_t count);
void scheduler_block_thread(NevaThread* t, BlockReason reason);
void scheduler_block_thread_until(NevaThread* t, BlockReason reason,
                                  uint64_t deadline_ns);
// Commit a prepared block at the syscall return boundary. Returns 1 when the
// caller must switch away, or 0 after consuming a concurrent wakeup and
// restoring the current thread to RUNNING.
int scheduler_commit_current_block(NevaThread* t);
void scheduler_cancel_current_block(NevaThread* t);
NevaThread* scheduler_get_thread(int idx);
int scheduler_request_kill(uint32_t pid, int exit_code);
int scheduler_request_signal_kill(uint32_t pid, int signal_number);
int scheduler_resume_thread(uint32_t pid);
int scheduler_signal_thread(NevaThread* thread, int signal_number);
void scheduler_signal_orphaned(NevaThread* thread);
void scheduler_signal_action(NevaThread* thread, int sig, sighandler_t handler,
                             uint32_t mask, int update, TrapFrame* frame);
uint32_t scheduler_signal_mask(NevaThread* thread, int operation, uint32_t mask);
int scheduler_signal_suspend(NevaThread* thread, uint32_t mask, TrapFrame* frame);
NevaStatus scheduler_signal_process_group(NevaThread* const* members,
                                          uint32_t member_count,
                                          int signal_number, uint32_t unmasked_member_pid,
                                          int orphaned_terminal_access);

// Blocking syscalls prepare their saved TrapFrame before switching away.
NevaStatus scheduler_wait_child(NevaThread* parent, uint32_t child_selector,
                                uint32_t options, uint64_t deadline_ns,
                                TrapFrame* frame, int* blocked_out);
NevaStatus scheduler_wait_child_capability(
    NevaThread* parent, uint32_t selector_type, uint64_t selector_id,
    uint32_t selector_generation, uint32_t options, uint64_t deadline_ns,
    TrapFrame* frame, int* blocked_out);
void scheduler_sleep_current(NevaThread* thread, uint64_t milliseconds);

NevaStatus scheduler_futex_wait(NevaThread* thread, uintptr_t uaddr, uint32_t op,
                                uint32_t expected, uint64_t deadline_ns,
                                TrapFrame* frame, int* blocked_out);
int64_t scheduler_futex_wake(NevaThread* thread, uintptr_t uaddr, uint32_t op,
                             uint32_t max_wake);
int64_t scheduler_futex_requeue(NevaThread* thread, uintptr_t uaddr,
                                uint32_t op, uint32_t max_wake,
                                uint32_t max_requeue, uintptr_t uaddr2);
int64_t scheduler_futex_cmp_requeue(NevaThread* thread, uintptr_t uaddr,
                                    uint32_t op, uint32_t max_wake,
                                    uint32_t max_requeue, uintptr_t uaddr2,
                                    uint32_t expected);
void scheduler_futex_wake_private(AddressSpace* as, uintptr_t uaddr,
                                  uint32_t max_wake);
void scheduler_futex_clear_and_wake(NevaThread* thread, uintptr_t uaddr);

// Per-CPU timer tick — check system-wide monotonic sleep deadlines.
void scheduler_tick(void);
void scheduler_rearm_local_timer(void);
uint64_t scheduler_uptime_ms(void);
uint64_t scheduler_uptime_ticks_get(void);

// Idle loop entry point for secondary CPUs
void scheduler_idle(void);
