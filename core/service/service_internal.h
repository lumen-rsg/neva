#pragma once

#include "physical_access.h"
#include "service_runtime.h"
#include "boot_bundle_runtime.h"

#include "credential.h"
#include "block_service.h"

#include "debug.h"
#include "event.h"
#include "filesystem_service.h"
#include "handle.h"
#include "ipc_buffer.h"
#include "job_control.h"
#include "tty.h"
#include "mmu.h"
#include "pmm.h"
#include "process_image.h"
#include "process_authority.h"
#include "prng.h"
#include "service_queue.h"
#include "service_format.h"
#include "spinlock.h"
#include "user_access.h"
#include "vfs.h"
#include "vm.h"
#include "device_resource.h"
#include "audit_metrics.h"

#include <stddef.h>
#include <stdint.h>

extern void* kmalloc(size_t size);
extern void kfree(void* pointer);

typedef struct NevaServicePort NevaServicePort;
typedef struct NevaRemoteObject NevaRemoteObject;
typedef struct NevaServiceBinding NevaServiceBinding;
typedef struct NevaProcessFactory NevaProcessFactory;
typedef struct NevaJobControl NevaJobControl;
typedef struct NevaProcessGroup NevaProcessGroup;

#define PROCESS_EXIT_WAITER_MAX 32U
// Dedicated global payload ceiling for kernel-originated pager fault upcalls
// so unprivileged userspace IPC flooding cannot starve page-fault delivery.
#define NEVA_SERVICE_PAGER_GLOBAL_PAYLOAD_MAX (64U * 1024U)

typedef enum {
    SERVICE_CALL_FREE = 0,
    SERVICE_CALL_QUEUED,
    SERVICE_CALL_DISPATCHED,
    SERVICE_CALL_REPLYING,
    SERVICE_CALL_COMPLETED,
} ServiceCallState;

typedef struct {
    uint64_t queue_sequence;
    ServiceCallState state;
    uint8_t asynchronous;
    uint8_t async_slot;
    uint8_t pager_delivery;
    uint8_t durable_transfer_mask;
    uint8_t payload_writable;
    uint32_t caller_pid;
    uint32_t caller_tgid;
    int32_t caller_sched_index;
    uint32_t caller_exec_generation;
    AddressSpace* caller_address_space;
    uint16_t caller_euid;
    uint16_t caller_egid;
    uint32_t binding_generation;
    uint32_t method;
    uint32_t remote_object_type;
    uint64_t invocation_id;
    uint64_t interface_id;
    uint64_t object_id;
    uint64_t arg0;
    uint64_t arg1;
    NevaObject* transfer_objects[NEVA_SERVICE_TRANSFER_MAX];
    uint32_t transfer_rights[NEVA_SERVICE_TRANSFER_MAX];
    uint32_t transfer_flags[NEVA_SERVICE_TRANSFER_MAX];
    uintptr_t payload_paddr;
    uintptr_t payload_user_vaddr;
    uint32_t payload_length;
    uint64_t result;
    uint64_t pager_cookie;
    neva_handle_t reply_handle;
    ServiceKernelCallCompletion kernel_completion;
    void* kernel_context;
} ServiceCall;

_Static_assert(offsetof(ServiceCall, queue_sequence) == 0,
               "service queue selector requires a leading sequence");
_Static_assert(NEVA_THREAD_ASYNC_SERVICE_SLOTS
                   == NEVA_SERVICE_CALLS_PER_PROCESS_MAX,
               "thread async service slot count must match ABI max");

struct NevaServicePort {
    NevaObject base;
    uint8_t _lock_pad[64U - sizeof(NevaObject)];
    SpinLock lock;
    NevaEvent* activation_event;
    NevaProcessFactory* factory;
    NevaServiceBinding* current_binding;
    uint64_t port_id;
    uint64_t interface_id;
    uint64_t next_invocation;
    uint64_t next_queue_sequence;
    uint32_t generation;
    uint32_t flags;
    uint16_t queue_limit;
    uint16_t inflight_limit;
    uint16_t queued_calls;
    uint16_t inflight_calls;
    uint32_t payload_bytes;
    uint32_t free_mask;
    uint8_t queue_head;
    uint8_t queue_tail;
    uint8_t queue_init;
    uint8_t queue_next[NEVA_SERVICE_INFLIGHT_MAX];
    uint8_t queue_prev[NEVA_SERVICE_INFLIGHT_MAX];
    ServiceCall* calls;
    NevaRemoteObject* remotes; // Weak list; remote destruction unlinks under port lock.
};

struct NevaRemoteObject {
    NevaObject base;
    NevaRemoteObject* next;
    NevaRemoteObject* prev;
    uint32_t open_flags;
    NevaServicePort* port;
    uint64_t interface_id;
    uint64_t object_id;
    uint32_t method_rights;
    uint32_t flags;
};

struct NevaServiceBinding {
    NevaObject base;
    NevaServicePort* port;
    NevaServiceDomain* domain;
    NevaEvent* receive_event;
    NevaEvent* peer_event;
    uint32_t owner_pid;
    uint32_t generation;
    uint32_t state;
};

struct NevaProcessObject {
    NevaObject base;
    SpinLock lock;
    NevaServiceDomain* domain;
    NevaThread* thread;
    uint32_t process_id;
    uint32_t parent_process_id;
    uint32_t generation;
    uint32_t state;
    uint32_t last_transition;
    int32_t exit_status;
    uint64_t state_sequence;
    uint64_t job_control_id;
    uint64_t session_id;
    uint64_t process_group_id;
    uint32_t process_group_generation;
    uint32_t job_flags;
    uint64_t established_session_id;
    NevaProcessGroup* job_group;
    NevaEvent* state_event;
    uint16_t uid;
    uint16_t gid;
    uint16_t euid;
    uint16_t egid;
    uint8_t resume_consumed;
    uint8_t exec_committed;
    uint8_t exit_waiter_count;
    uint32_t exec_generation;
    uint32_t reserved_handles;
    VmQuota reserved_quota;
    NevaEvent* exit_waiters[PROCESS_EXIT_WAITER_MAX];
};

struct NevaProcessGroup {
    NevaObject base;
    NevaJobControl* job_control;
    NevaEvent* state_event;
    uint64_t job_control_id;
    uint64_t session_id;
    uint64_t process_group_id;
    uint64_t state_sequence;
    uint32_t generation;
    uint32_t leader_process_id;
    uint32_t leader_process_generation;
    uint32_t session_leader_process_id;
    uint32_t member_count;
    uint32_t flags;
    uint8_t retired;
    NevaProcessObject* members[NEVA_PROCESS_GROUP_MAX_MEMBERS];
};

struct NevaJobControl {
    NevaObject base;
    uint32_t orphan_dirty;
    SpinLock lock;
    uint64_t job_control_id;
    uint32_t generation;
    uint32_t manager_process_id;
    uint32_t manager_process_generation;
    uint32_t max_groups;
    uint32_t max_members;
    uint32_t group_count;
    uint32_t member_count;
    uint8_t terminating;
    NevaServicePort* manager_port;
    NevaProcessGroup* groups[NEVA_JOB_CONTROL_MAX_GROUPS];
};

struct NevaServiceDomain {
    NevaObject base;
    SpinLock lock;
    NevaDomainLimitsV1 limits;
    NevaEvent* empty_event;
    uint32_t domain_id;
    uint32_t generation;
    uint32_t state;
    uint32_t process_count;
    uint32_t handle_count;
    VmQuota quota;
    NevaProcessFactory* factory;
    uint32_t member_pids[NEVA_DOMAIN_MAX_PROCESSES];
};

struct NevaProcessFactory {
    NevaObject base;
    NevaDomainLimitsV1 ceiling;
    uint32_t factory_id;
    uint32_t owner_pid;
    uint16_t owner_uid;
    uint16_t max_domains;
    uint16_t domain_count;
    uint8_t user_scoped;
    uint8_t owner_bound;
    uint32_t max_ports;
    uint32_t port_count;
    SpinLock lock;
};

// Shared inline helpers (also used directly by white-box host tests).
static inline uint32_t service_next_nonzero(uint32_t* value) {
    uint32_t result = (*value)++;
    if (result == 0) result = (*value)++;
    return result;
}

static inline int proc_state_live(uint32_t state) {
    return state != NEVA_PROCESS_TERMINATING
        && state != NEVA_PROCESS_EXITED;
}

typedef struct {
    _Alignas(64) uint32_t value;
    uint8_t pad[64 - sizeof(uint32_t)];
} NevaCachelineU32;

extern NevaCachelineU32 g_job_orphan_dirty_count;

static inline void proc_job_mark_orphan_dirty(NevaJobControl* job) {
    if (!job) return;
    if (__atomic_exchange_n(&job->orphan_dirty, 1U, __ATOMIC_ACQ_REL) == 0U) {
        __atomic_fetch_add(&g_job_orphan_dirty_count.value, 1U, __ATOMIC_RELEASE);
    }
}

static inline void proc_job_clear_orphan_dirty(NevaJobControl* job) {
    if (!job) return;
    if (__atomic_exchange_n(&job->orphan_dirty, 0U, __ATOMIC_ACQ_REL) != 0U) {
        __atomic_fetch_sub(&g_job_orphan_dirty_count.value, 1U, __ATOMIC_RELEASE);
    }
}

static inline void proc_group_remove_from_job_locked(NevaJobControl* job,
                                                     NevaProcessGroup* group) {
    for (uint32_t i = 0; i < job->group_count; i++) {
        if (job->groups[i] != group) continue;
        for (uint32_t j = i + 1U; j < job->group_count; j++) {
            job->groups[j - 1U] = job->groups[j];
        }
        job->groups[--job->group_count] = NULL;
        proc_job_mark_orphan_dirty(job);
        // Group objects are never reused. Preserve their identity for retained
        // wait selectors after the last member exits; retired gates mutation.
        group->retired = 1;
        group->state_sequence++;
        if (group->state_sequence == 0) group->state_sequence = 1;
        break;
    }
}

// Shared runtime globals (core/service/service_runtime.c & core/proc/process_group.c)
extern NevaProcessFactory g_root_factory;
extern uint32_t g_next_domain_id;
extern uint32_t g_next_process_generation;
extern uint32_t g_next_factory_id;
extern uint32_t g_next_job_control_id;
extern uint32_t g_next_job_control_generation;
extern uint32_t g_next_process_group_id;
extern uint32_t g_next_process_group_generation;
extern uint32_t g_next_session_identity;
extern uint64_t g_next_port_id;
extern NevaProcessObject* g_bootstrap_init_process;
extern void (*g_init_recovery_handler)(void);
extern uint8_t g_runtime_ready;
extern SpinLock g_port_registry_lock;
extern NevaServicePort* g_ports[64];
extern uint32_t g_service_payload_bytes;
extern uint32_t g_service_pager_payload_bytes;
extern SpinLock g_bootstrap_catalog_lock;
extern NevaObject* g_bootstrap_catalog;
extern uint32_t g_bootstrap_catalog_rights;
extern uint32_t g_bootstrap_catalog_owner;

// Object vtables
extern const INevaObjectVTable g_process_vtable;
extern const INevaObjectVTable g_domain_vtable;
extern const INevaObjectVTable g_job_control_vtable;
extern const INevaObjectVTable g_process_group_vtable;
extern const INevaObjectVTable g_factory_vtable;
extern const INevaObjectVTable g_port_vtable;
extern const INevaObjectVTable g_remote_vtable;
extern const INevaObjectVTable g_binding_vtable;

// Process domain helpers (core/proc/process_domain.c)
int proc_domain_limits_valid(const NevaDomainLimitsV1* limits,
                             const NevaDomainLimitsV1* ceiling);
NevaServiceDomain* proc_domain_create(NevaProcessFactory* factory,
                                      const NevaDomainLimitsV1* limits);
NevaStatus proc_domain_reserve_process(NevaServiceDomain* domain,
                                       const VmQuota* quota,
                                       uint32_t handles);
NevaStatus proc_domain_quota_charge(void* context, const VmQuota* delta);
void proc_domain_quota_release(void* context, const VmQuota* delta);
void proc_domain_release_reservation(NevaServiceDomain* domain,
                                     const VmQuota* quota,
                                     uint32_t handles, uint32_t pid);
int proc_domain_publish_member(NevaServiceDomain* domain, uint32_t pid);

// Process object helpers (core/proc/process/)
NevaProcessObject* proc_object_create(NevaThread* thread,
                                      NevaServiceDomain* domain,
                                      uint32_t initial_state);
uint64_t proc_object_rpc(NevaObject* object, const NevaMessage* message);

// Process factory helpers (core/proc/factory/)
NevaStatus proc_factory_authorize_user(NevaProcessFactory* factory,
                                       NevaThread* caller, int claim);
NevaStatus proc_factory_spawn(NevaProcessFactory* factory,
                              const NevaMessage* message);
uint64_t proc_factory_create_job_control(const NevaMessage* message);

// Job control & process group helpers (core/proc/job/ & core/proc/group/)
void proc_job_refresh_orphans(NevaJobControl* job);
NevaStatus proc_group_attach_locked(NevaJobControl* job,
                                    NevaProcessGroup* group,
                                    NevaProcessObject* process,
                                    uint32_t process_flags);
uint64_t proc_job_create_group(NevaJobControl* job, const NevaMessage* message);
uint64_t proc_job_change_member(NevaJobControl* job, const NevaMessage* message,
                                int joining);
void proc_job_control_detach_exit(NevaProcessObject* process);
NevaProcessGroup* proc_group_pin(NevaProcessObject* process);
uint64_t proc_change_group(NevaProcessObject* process,
                           const NevaMessage* message, int new_session);

// Service port & call helpers (core/service/service_port.c & service_call.c)
int service_remote_type_matches_interface(uint32_t type, uint64_t interface_id);
int service_remote_type_valid(uint32_t type);
void service_retire_binding(NevaServiceBinding* binding);
int service_pair_payload_valid(uintptr_t payload, uint32_t length,
                               neva_handle_t first, neva_handle_t second);
int service_deadline_expired(uint64_t deadline);
void service_release_payload(NevaServicePort* port, uintptr_t paddr,
                             uint32_t length);
void service_release_call_resources(NevaServicePort* port,
                                    const ServiceCall* call);
void service_release_call_resources_no_port_lock(const ServiceCall* call);
void service_release_borrowed_handles(NevaThread* server);
void service_forget_durable_handles(NevaThread* server);
void service_abort_received_handles(NevaThread* server);
void service_notify_kernel_completion(const ServiceCall* call,
                                      NevaStatus status, NevaThread* server);
int service_pager_fault_record_valid(const NevaPagerFaultV1* fault);
void service_cancel_calls(uint32_t process_id);
void service_release_thread_async_slots(NevaThread* thread);
void service_wake_sync_caller(uint32_t pid, NevaStatus status,
                              neva_handle_t reply_handle);
int service_wake_sync_caller_thread(NevaThread* caller, uint64_t result,
                                    neva_handle_t reply_handle);
void service_try_wake_async_waiter(NevaServicePort* port, NevaThread* caller,
                                   uint64_t invocation, uint8_t async_slot);
void service_port_link_remote_locked(NevaServicePort* port,
                                     NevaRemoteObject* remote);
void service_fail_dispatched_call(NevaServicePort* port,
                                  const ServiceCall* delivered,
                                  NevaStatus status);

// O(1) ServicePort slot bitmap, FIFO queue, invocation-ID indexing, and
// lock-free global payload quota helpers (NV-C04 / PERF-IPC-08).
#define SERVICE_SLOT_NONE 0xFFU

static inline uint32_t service_port_full_mask(const NevaServicePort* port) {
    uint32_t limit = port->inflight_limit;
    if (limit > NEVA_SERVICE_INFLIGHT_MAX) limit = NEVA_SERVICE_INFLIGHT_MAX;
    return limit == 32U ? UINT32_MAX : ((1U << limit) - 1U);
}

static inline void service_port_ensure_init_locked(NevaServicePort* port) {
    if (__builtin_expect(port->queue_init != 0U, 1)) return;
    port->free_mask = service_port_full_mask(port);
    port->queue_head = SERVICE_SLOT_NONE;
    port->queue_tail = SERVICE_SLOT_NONE;
    for (uint32_t i = 0; i < NEVA_SERVICE_INFLIGHT_MAX; i++) {
        port->queue_next[i] = SERVICE_SLOT_NONE;
        port->queue_prev[i] = SERVICE_SLOT_NONE;
    }
    port->queue_init = 1U;
}

static inline uint32_t service_port_alloc_slot_locked(NevaServicePort* port) {
    service_port_ensure_init_locked(port);
    uint32_t avail = port->free_mask & service_port_full_mask(port);
    if (avail == 0U) return SERVICE_QUEUE_INDEX_NONE;
    uint32_t slot = (uint32_t)__builtin_ctz(avail);
    port->free_mask &= ~(1U << slot);
    return slot;
}

static inline void service_port_enqueue_slot_locked(NevaServicePort* port,
                                                    uint32_t slot) {
    port->queue_prev[slot] = port->queue_tail;
    port->queue_next[slot] = SERVICE_SLOT_NONE;
    if (port->queue_tail != SERVICE_SLOT_NONE) {
        port->queue_next[port->queue_tail] = (uint8_t)slot;
    } else {
        port->queue_head = (uint8_t)slot;
    }
    port->queue_tail = (uint8_t)slot;
}

static inline void service_port_unlink_queued_locked(NevaServicePort* port,
                                                     uint32_t slot) {
    uint8_t prev = port->queue_prev[slot];
    uint8_t next = port->queue_next[slot];
    if (prev != SERVICE_SLOT_NONE) {
        port->queue_next[prev] = next;
    } else if (port->queue_head == slot) {
        port->queue_head = next;
    }
    if (next != SERVICE_SLOT_NONE) {
        port->queue_prev[next] = prev;
    } else if (port->queue_tail == slot) {
        port->queue_tail = prev;
    }
    port->queue_prev[slot] = SERVICE_SLOT_NONE;
    port->queue_next[slot] = SERVICE_SLOT_NONE;
}

static inline uint32_t service_port_dequeue_slot_locked(NevaServicePort* port) {
    service_port_ensure_init_locked(port);
    uint8_t head = port->queue_head;
    if (head == SERVICE_SLOT_NONE) return SERVICE_QUEUE_INDEX_NONE;
    service_port_unlink_queued_locked(port, head);
    return (uint32_t)head;
}

static inline void service_port_free_slot_locked(NevaServicePort* port,
                                                 uint32_t slot) {
    if (port->calls[slot].state == SERVICE_CALL_QUEUED) {
        service_port_unlink_queued_locked(port, slot);
    }
    port->calls[slot] = (ServiceCall){ 0 };
    port->free_mask |= (1U << slot);
}

static inline uint64_t service_make_invocation_id(uint32_t generation,
                                                  uint64_t* next_inv,
                                                  uint32_t slot) {
    uint32_t seq = (uint32_t)(((*next_inv)++) & 0x07FFFFFFULL);
    if (seq == 0U) seq = (uint32_t)(((*next_inv)++) & 0x07FFFFFFULL);
    return ((uint64_t)generation << 32)
        | ((uint64_t)seq << 5)
        | (uint64_t)(slot & 0x1FU);
}

static inline uint32_t service_invocation_slot(uint64_t invocation) {
    return (uint32_t)(invocation & 0x1FU);
}

static inline int service_global_payload_reserve(uint32_t length) {
    if (length == 0U) return 0;
    uint32_t cur = __atomic_load_n(&g_service_payload_bytes, __ATOMIC_RELAXED);
    for (;;) {
        if (length > NEVA_SERVICE_GLOBAL_PAYLOAD_MAX - cur) return -1;
        if (__atomic_compare_exchange_n(&g_service_payload_bytes, &cur,
                                        cur + length, 0, __ATOMIC_ACQ_REL,
                                        __ATOMIC_RELAXED)) {
            return 0;
        }
    }
}

static inline void service_global_payload_release(uint32_t length) {
    if (length == 0U) return;
    uint32_t cur = __atomic_load_n(&g_service_payload_bytes, __ATOMIC_RELAXED);
    for (;;) {
        uint32_t next = length <= cur ? cur - length : 0U;
        if (__atomic_compare_exchange_n(&g_service_payload_bytes, &cur, next,
                                        0, __ATOMIC_RELEASE,
                                        __ATOMIC_RELAXED)) {
            return;
        }
    }
}

static inline int service_pager_payload_reserve(uint32_t length) {
    if (length == 0U) return 0;
    uint32_t cur = __atomic_load_n(&g_service_pager_payload_bytes,
                                   __ATOMIC_RELAXED);
    for (;;) {
        if (length > NEVA_SERVICE_PAGER_GLOBAL_PAYLOAD_MAX - cur) return -1;
        if (__atomic_compare_exchange_n(&g_service_pager_payload_bytes, &cur,
                                        cur + length, 0, __ATOMIC_ACQ_REL,
                                        __ATOMIC_RELAXED)) {
            return 0;
        }
    }
}

static inline void service_pager_payload_release(uint32_t length) {
    if (length == 0U) return;
    uint32_t cur = __atomic_load_n(&g_service_pager_payload_bytes,
                                   __ATOMIC_RELAXED);
    for (;;) {
        uint32_t next = length <= cur ? cur - length : 0U;
        if (__atomic_compare_exchange_n(&g_service_pager_payload_bytes, &cur,
                                        next, 0, __ATOMIC_RELEASE,
                                        __ATOMIC_RELAXED)) {
            return;
        }
    }
}

static inline NevaThread* service_resolve_thread(uint32_t pid,
                                                 int32_t sched_index) {
    if (pid == 0U) return NULL;
    if (sched_index >= 0 && sched_index < NEVA_MAX_THREADS) {
        NevaThread* t = scheduler_get_thread(sched_index);
        if (t) {
            if (t->id == pid && t->state < THREAD_DYING) return t;
            scheduler_thread_release(t);
        }
    }
    return scheduler_find_by_pid(pid);
}
