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
    uint32_t caller_pid;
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

struct NevaServicePort {
    NevaObject base;
    SpinLock lock;
    NevaEvent* activation_event;
    NevaProcessFactory* factory;
    NevaServiceBinding* current_binding;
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
    ServiceCall* calls;
    NevaRemoteObject* remotes; // Weak list; remote destruction unlinks under port lock.
};

struct NevaRemoteObject {
    NevaObject base;
    NevaRemoteObject* next;
    uint32_t open_flags;
    NevaServicePort* port;
    uint64_t interface_id;
    uint64_t object_id;
    uint32_t method_rights;
    uint32_t flags;
};

static int remote_type_matches_interface(uint32_t type, uint64_t interface_id) {
    switch (type) {
    case NEVA_OBJECT_REMOTE_OBJECT:
        return 1;
    case NEVA_OBJECT_NAMESPACE_VIEW:
        return interface_id == NEVA_NAMESPACE_INTERFACE_ID;
    case NEVA_OBJECT_DIRECTORY:
        return interface_id == NEVA_DIRECTORY_INTERFACE_ID;
    case NEVA_OBJECT_REMOTE_FILE:
        return interface_id == NEVA_FILE_INTERFACE_ID;
    case NEVA_OBJECT_FILE_DESCRIPTION:
        return interface_id == NEVA_FILE_DESCRIPTION_INTERFACE_ID;
    case NEVA_OBJECT_MOUNT_PROVIDER:
        return interface_id == NEVA_MOUNT_PROVIDER_INTERFACE_ID;
    case NEVA_OBJECT_PAGER_FILE:
        return interface_id == NEVA_PAGER_FILE_INTERFACE_ID;
    case NEVA_OBJECT_TTY_CONTROLLER:
        return interface_id == NEVA_TTY_CONTROLLER_INTERFACE_ID;
    case NEVA_OBJECT_PTY_MASTER:
        return interface_id == NEVA_PTY_MASTER_INTERFACE_ID;
    case NEVA_OBJECT_PTY_SLAVE:
        return interface_id == NEVA_PTY_SLAVE_INTERFACE_ID;
    default:
        return 0;
    }
}

static int remote_type_valid(uint32_t type) {
    return type == NEVA_OBJECT_REMOTE_OBJECT
        || type == NEVA_OBJECT_NAMESPACE_VIEW
        || type == NEVA_OBJECT_DIRECTORY
        || type == NEVA_OBJECT_REMOTE_FILE
        || type == NEVA_OBJECT_FILE_DESCRIPTION
        || type == NEVA_OBJECT_MOUNT_PROVIDER
        || type == NEVA_OBJECT_PAGER_FILE
        || type == NEVA_OBJECT_TTY_CONTROLLER
        || type == NEVA_OBJECT_PTY_MASTER
        || type == NEVA_OBJECT_PTY_SLAVE;
}

static int service_pair_payload_valid(uintptr_t payload, uint32_t length,
                                      neva_handle_t first,
                                      neva_handle_t second) {
    if (!payload || length < 16U) return 0;
    const uint32_t* words = physical_to_kernel(payload);
    return words[2] == first && words[3] == second;
}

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

static NevaProcessFactory g_root_factory;
static uint32_t g_next_domain_id = 1;
static uint32_t g_next_process_generation = 1;
static uint32_t g_next_factory_id = 1;
static uint32_t g_next_job_control_id = 1;
static uint32_t g_next_job_control_generation = 1;
static uint32_t g_next_process_group_id = 1;
static uint32_t g_next_process_group_generation = 1;
static uint32_t g_next_session_identity = 1;
static NevaProcessObject* g_bootstrap_init_process;
static void (*g_init_recovery_handler)(void);
static uint8_t g_runtime_ready;
static SpinLock g_port_registry_lock;
static NevaServicePort* g_ports[64];
static uint32_t g_service_payload_bytes;
static SpinLock g_bootstrap_catalog_lock;
static NevaObject* g_bootstrap_catalog;
static uint32_t g_bootstrap_catalog_rights;
static uint32_t g_bootstrap_catalog_owner;

static uint64_t process_rpc(NevaObject* object, const NevaMessage* message);
static uint64_t domain_rpc(NevaObject* object, const NevaMessage* message);
static uint64_t factory_rpc(NevaObject* object, const NevaMessage* message);
static uint64_t port_rpc(NevaObject* object, const NevaMessage* message);
static uint64_t remote_rpc(NevaObject* object, const NevaMessage* message);
static uint64_t binding_rpc(NevaObject* object, const NevaMessage* message);
static uint64_t job_control_rpc(NevaObject* object,
                                const NevaMessage* message);
static uint64_t process_group_rpc(NevaObject* object,
                                  const NevaMessage* message);
static void port_destroy(NevaObject* object);
static void remote_destroy(NevaObject* object);
static void binding_destroy(NevaObject* object);
static void process_destroy(NevaObject* object);
static void domain_destroy(NevaObject* object);
static void job_control_destroy(NevaObject* object);
static void process_group_destroy(NevaObject* object);
static void service_cancel_calls(uint32_t process_id);

static const INevaObjectVTable process_vtable = {
    .destroy = process_destroy,
    .get_type = NULL,
    .rpc = process_rpc,
};

static const INevaObjectVTable domain_vtable = {
    .destroy = domain_destroy,
    .get_type = NULL,
    .rpc = domain_rpc,
};

static const INevaObjectVTable job_control_vtable = {
    .destroy = job_control_destroy,
    .get_type = NULL,
    .rpc = job_control_rpc,
};

static const INevaObjectVTable process_group_vtable = {
    .destroy = process_group_destroy,
    .get_type = NULL,
    .rpc = process_group_rpc,
};

static void process_destroy(NevaObject* object) {
    NevaProcessObject* process = (NevaProcessObject*)object;
    for (uint32_t i = 0; i < process->exit_waiter_count; i++) {
        object_release(&process->exit_waiters[i]->base);
    }
    if (process->state_event) object_release(&process->state_event->base);
    if (process->job_group) object_release(&process->job_group->base);
    object_release(&process->domain->base);
    kfree(process);
}

static void process_group_destroy(NevaObject* object) {
    NevaProcessGroup* group = (NevaProcessGroup*)object;
    if (group->state_event) object_release(&group->state_event->base);
    for (uint32_t i = 0; i < group->member_count; i++) {
        object_release(&group->members[i]->base);
    }
    if (group->job_control) object_release(&group->job_control->base);
    kfree(group);
}

static void job_control_destroy(NevaObject* object) {
    NevaJobControl* job = (NevaJobControl*)object;
    uint64_t flags = spinlock_acquire_irqsave(&job->lock);
    job->terminating = 1;
    KASSERT(job->group_count == 0 && job->member_count == 0,
            "JobControl destroyed with live membership");
    NevaServicePort* manager_port = job->manager_port;
    job->manager_port = NULL;
    spinlock_release(&job->lock);
    spinlock_irq_restore(flags);
    if (manager_port) object_release(&manager_port->base);
    kfree(job);
}

static void domain_destroy(NevaObject* object) {
    NevaServiceDomain* domain = (NevaServiceDomain*)object;
    object_release(&domain->empty_event->base);
    if (domain->factory) {
        uint64_t flags = spinlock_acquire_irqsave(&domain->factory->lock);
        if (domain->factory->domain_count > 0) domain->factory->domain_count--;
        spinlock_release(&domain->factory->lock);
        spinlock_irq_restore(flags);
        object_release(&domain->factory->base);
    }
    kfree(domain);
}

static void factory_destroy(NevaObject* object) {
    kfree(object);
}

static const INevaObjectVTable factory_vtable = {
    .destroy = factory_destroy,
    .get_type = NULL,
    .rpc = factory_rpc,
};

static const INevaObjectVTable port_vtable = {
    .destroy = port_destroy,
    .get_type = NULL,
    .rpc = port_rpc,
};

static const INevaObjectVTable remote_vtable = {
    .destroy = remote_destroy,
    .get_type = NULL,
    .rpc = remote_rpc,
};

static const INevaObjectVTable binding_vtable = {
    .destroy = binding_destroy,
    .get_type = NULL,
    .rpc = binding_rpc,
};

static uint32_t next_nonzero(uint32_t* value) {
    uint32_t result = (*value)++;
    if (result == 0) result = (*value)++;
    return result;
}

static int domain_limits_valid(const NevaDomainLimitsV1* limits,
                               const NevaDomainLimitsV1* ceiling) {
    if (!limits || !ceiling || limits->magic != NEVA_DOMAIN_LIMITS_MAGIC
        || limits->version != NEVA_SERVICE_ABI_VERSION
        || limits->size != sizeof(*limits)
        || (limits->flags & ~NEVA_DOMAIN_FLAGS_MASK) != 0
        || (limits->flags & ~ceiling->flags) != 0
        || limits->reserved != 0 || limits->max_processes == 0
        || limits->max_processes > ceiling->max_processes
        || limits->max_handles == 0
        || limits->max_handles > ceiling->max_handles
        || limits->max_reserved_pages == 0
        || limits->max_reserved_pages > ceiling->max_reserved_pages
        || limits->max_committed_private_pages == 0
        || limits->max_committed_private_pages
               > ceiling->max_committed_private_pages
        || limits->max_resident_pages == 0
        || limits->max_resident_pages > ceiling->max_resident_pages
        || limits->max_shared_mapped_pages
               > ceiling->max_shared_mapped_pages
        || limits->max_pinned_pages > ceiling->max_pinned_pages) {
        return 0;
    }
    return 1;
}

static NevaServiceDomain* domain_create(NevaProcessFactory* factory,
                                        const NevaDomainLimitsV1* limits) {
    if (!factory) return NULL;
    uint64_t factory_flags = spinlock_acquire_irqsave(&factory->lock);
    if (factory->domain_count >= factory->max_domains) {
        spinlock_release(&factory->lock);
        spinlock_irq_restore(factory_flags);
        return NULL;
    }
    factory->domain_count++;
    spinlock_release(&factory->lock);
    spinlock_irq_restore(factory_flags);

    NevaServiceDomain* domain = (NevaServiceDomain*)kmalloc(sizeof(*domain));
    NevaEvent* empty = event_create(1, 1);
    if (!domain || !empty) {
        if (empty) empty->base.vtable->destroy(&empty->base);
        if (domain) kfree(domain);
        factory_flags = spinlock_acquire_irqsave(&factory->lock);
        factory->domain_count--;
        spinlock_release(&factory->lock);
        spinlock_irq_restore(factory_flags);
        return NULL;
    }
    object_init_typed(&domain->base, &domain_vtable,
                      NEVA_OBJECT_SERVICE_DOMAIN);
    domain->limits = *limits;
    domain->domain_id = next_nonzero(&g_next_domain_id);
    domain->generation = 1;
    domain->state = NEVA_DOMAIN_OPEN;
    domain->empty_event = empty;
    domain->factory = (NevaProcessFactory*)object_acquire(&factory->base);
    object_acquire(&empty->base);
    return domain;
}

static NevaProcessObject* process_object_create(NevaThread* thread,
                                                NevaServiceDomain* domain,
    uint32_t initial_state) {
    NevaProcessObject* process = (NevaProcessObject*)kmalloc(sizeof(*process));
    NevaEvent* state_event = event_create(0, UINT64_MAX);
    if (!process || !state_event) {
        if (state_event) state_event->base.vtable->destroy(&state_event->base);
        if (process) kfree(process);
        return NULL;
    }
    object_init_typed(&process->base, &process_vtable, NEVA_OBJECT_PROCESS);
    object_acquire(&state_event->base);
    process->state_event = state_event;
    process->domain = (NevaServiceDomain*)object_acquire(&domain->base);
    process->thread = thread;
    process->process_id = thread->id;
    process->parent_process_id = 0;
    process->generation = next_nonzero(&g_next_process_generation);
    thread->service_process_id = process->process_id;
    thread->service_process_generation = process->generation;
    process->state = initial_state;
    process->last_transition = initial_state == NEVA_PROCESS_RUNNING
        ? NEVA_PROCESS_TRANSITION_RUNNING : NEVA_PROCESS_TRANSITION_CREATED;
    process->state_sequence = 1;
    process->uid = thread->uid;
    process->gid = thread->gid;
    process->euid = thread->euid;
    process->egid = thread->egid;
    return process;
}

static NevaStatus domain_reserve_process(NevaServiceDomain* domain,
                                         const VmQuota* quota,
                                         uint32_t handles) {
    uint64_t flags = spinlock_acquire_irqsave(&domain->lock);
    NevaStatus status = NEVA_STATUS_OK;
    if (domain->state != NEVA_DOMAIN_OPEN) {
        status = NEVA_STATUS_BAD_STATE;
    } else if (domain->process_count >= domain->limits.max_processes
               || handles > domain->limits.max_handles - domain->handle_count
               || quota->reserved_pages
                      > domain->limits.max_reserved_pages
                            - domain->quota.reserved_pages
               || quota->committed_private_pages
                      > domain->limits.max_committed_private_pages
                            - domain->quota.committed_private_pages
               || quota->resident_pages
                      > domain->limits.max_resident_pages
                            - domain->quota.resident_pages
               || quota->shared_mapped_pages
                      > domain->limits.max_shared_mapped_pages
                            - domain->quota.shared_mapped_pages
               || quota->pinned_pages
                      > domain->limits.max_pinned_pages
                            - domain->quota.pinned_pages) {
        status = NEVA_STATUS_QUOTA_EXCEEDED;
        audit_metric_add(AUDIT_METRIC_QUOTA_REJECT, 1);
    } else {
        domain->process_count++;
        domain->handle_count += handles;
        domain->quota.reserved_pages += quota->reserved_pages;
        domain->quota.committed_private_pages += quota->committed_private_pages;
        domain->quota.resident_pages += quota->resident_pages;
        domain->quota.shared_mapped_pages += quota->shared_mapped_pages;
        domain->quota.pinned_pages += quota->pinned_pages;
        (void)event_state_consume(domain->empty_event);
    }
    spinlock_release(&domain->lock);
    spinlock_irq_restore(flags);
    return status;
}

static NevaStatus domain_quota_charge(void* context, const VmQuota* delta) {
    NevaServiceDomain* domain = (NevaServiceDomain*)context;
    if (!domain || !delta) return NEVA_STATUS_INVALID_ARGUMENT;
    uint64_t flags = spinlock_acquire_irqsave(&domain->lock);
    NevaStatus status = NEVA_STATUS_OK;
    if (domain->state != NEVA_DOMAIN_OPEN) {
        status = NEVA_STATUS_BAD_STATE;
    } else if (delta->reserved_pages
                       > domain->limits.max_reserved_pages
                             - domain->quota.reserved_pages
               || delta->committed_private_pages
                      > domain->limits.max_committed_private_pages
                            - domain->quota.committed_private_pages
               || delta->resident_pages
                      > domain->limits.max_resident_pages
                            - domain->quota.resident_pages
               || delta->shared_mapped_pages
                      > domain->limits.max_shared_mapped_pages
                            - domain->quota.shared_mapped_pages
               || delta->pinned_pages
                      > domain->limits.max_pinned_pages
                            - domain->quota.pinned_pages) {
        status = NEVA_STATUS_QUOTA_EXCEEDED;
        audit_metric_add(AUDIT_METRIC_QUOTA_REJECT, 1);
    } else {
        domain->quota.reserved_pages += delta->reserved_pages;
        domain->quota.committed_private_pages +=
            delta->committed_private_pages;
        domain->quota.resident_pages += delta->resident_pages;
        domain->quota.shared_mapped_pages += delta->shared_mapped_pages;
        domain->quota.pinned_pages += delta->pinned_pages;
    }
    spinlock_release(&domain->lock);
    spinlock_irq_restore(flags);
    return status;
}

static void domain_quota_release(void* context, const VmQuota* delta) {
    NevaServiceDomain* domain = (NevaServiceDomain*)context;
    if (!domain || !delta) return;
    uint64_t flags = spinlock_acquire_irqsave(&domain->lock);
    if (delta->reserved_pages <= domain->quota.reserved_pages) {
        domain->quota.reserved_pages -= delta->reserved_pages;
    }
    if (delta->committed_private_pages
        <= domain->quota.committed_private_pages) {
        domain->quota.committed_private_pages -=
            delta->committed_private_pages;
    }
    if (delta->resident_pages <= domain->quota.resident_pages) {
        domain->quota.resident_pages -= delta->resident_pages;
    }
    if (delta->shared_mapped_pages <= domain->quota.shared_mapped_pages) {
        domain->quota.shared_mapped_pages -= delta->shared_mapped_pages;
    }
    if (delta->pinned_pages <= domain->quota.pinned_pages) {
        domain->quota.pinned_pages -= delta->pinned_pages;
    }
    spinlock_release(&domain->lock);
    spinlock_irq_restore(flags);
}

NevaStatus service_domain_reserve_handles(NevaThread* thread, uint32_t count) {
    if (!thread || !thread->service_domain || count == 0) {
        return NEVA_STATUS_OK;
    }
    NevaServiceDomain* domain = thread->service_domain;
    uint64_t flags = spinlock_acquire_irqsave(&domain->lock);
    NevaStatus status = NEVA_STATUS_OK;
    if (domain->state != NEVA_DOMAIN_OPEN) {
        status = NEVA_STATUS_BAD_STATE;
    } else if (count > domain->limits.max_handles - domain->handle_count) {
        status = NEVA_STATUS_QUOTA_EXCEEDED;
        audit_metric_add(AUDIT_METRIC_QUOTA_REJECT, 1);
    } else {
        domain->handle_count += count;
    }
    spinlock_release(&domain->lock);
    spinlock_irq_restore(flags);
    return status;
}

void service_domain_release_handles(NevaThread* thread, uint32_t count) {
    if (!thread || !thread->service_domain || count == 0) return;
    NevaServiceDomain* domain = thread->service_domain;
    uint64_t flags = spinlock_acquire_irqsave(&domain->lock);
    if (count <= domain->handle_count) domain->handle_count -= count;
    spinlock_release(&domain->lock);
    spinlock_irq_restore(flags);
}

NevaStatus service_port_validate_pager_owner(
        NevaObject* object, const NevaThread* caller,
        uint32_t* generation_out) {
    if (!object || object->type != NEVA_OBJECT_SERVICE_PORT || !caller
        || !caller->service_domain || !generation_out) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaServicePort* port = (NevaServicePort*)object;
    uint64_t flags = spinlock_acquire_irqsave(&port->lock);
    NevaServiceBinding* binding = port->current_binding;
    NevaStatus status = NEVA_STATUS_OK;
    if (!binding || binding->state != NEVA_SERVICE_BINDING_CURRENT
        || binding->generation != port->generation) {
        status = NEVA_STATUS_BAD_STATE;
    } else if (binding->owner_pid != caller->id
               || binding->domain != caller->service_domain) {
        status = NEVA_STATUS_ACCESS_DENIED;
    } else {
        *generation_out = port->generation;
    }
    spinlock_release(&port->lock);
    spinlock_irq_restore(flags);
    return status;
}

static void domain_release_reservation(NevaServiceDomain* domain,
                                       const VmQuota* quota,
                                       uint32_t handles, uint32_t pid) {
    int became_empty = 0;
    uint64_t flags = spinlock_acquire_irqsave(&domain->lock);
    for (uint32_t i = 0; i < domain->limits.max_processes; i++) {
        if (domain->member_pids[i] == pid) domain->member_pids[i] = 0;
    }
    if (domain->process_count > 0) domain->process_count--;
    if (handles <= domain->handle_count) domain->handle_count -= handles;
    if (quota->reserved_pages <= domain->quota.reserved_pages) {
        domain->quota.reserved_pages -= quota->reserved_pages;
    }
    if (quota->committed_private_pages
        <= domain->quota.committed_private_pages) {
        domain->quota.committed_private_pages -= quota->committed_private_pages;
    }
    if (quota->resident_pages <= domain->quota.resident_pages) {
        domain->quota.resident_pages -= quota->resident_pages;
    }
    if (quota->shared_mapped_pages <= domain->quota.shared_mapped_pages) {
        domain->quota.shared_mapped_pages -= quota->shared_mapped_pages;
    }
    if (quota->pinned_pages <= domain->quota.pinned_pages) {
        domain->quota.pinned_pages -= quota->pinned_pages;
    }
    if (domain->process_count == 0) {
        if (domain->state == NEVA_DOMAIN_TERMINATING) {
            domain->state = NEVA_DOMAIN_EMPTY;
        }
        became_empty = 1;
    }
    spinlock_release(&domain->lock);
    spinlock_irq_restore(flags);
    if (became_empty) (void)event_signal(domain->empty_event, 1);
}

static int domain_publish_member(NevaServiceDomain* domain, uint32_t pid) {
    uint64_t flags = spinlock_acquire_irqsave(&domain->lock);
    int result = -1;
    for (uint32_t i = 0; i < domain->limits.max_processes; i++) {
        if (domain->member_pids[i] == 0) {
            domain->member_pids[i] = pid;
            result = 0;
            break;
        }
    }
    spinlock_release(&domain->lock);
    spinlock_irq_restore(flags);
    return result;
}

static NevaStatus map_startup_page(
    NevaThread* child, const NevaSpawnSpecView* view,
    const SpawnHandleTransfer* transfers, NevaObject* const* binding_objects,
    const neva_handle_t* predicted_handles, uint32_t domain_id,
    uint32_t startup_flags) {
    uintptr_t physical = pmm_alloc_committed_page();
    if (!physical) return NEVA_STATUS_NO_MEMORY;
    uint8_t* page = physical_to_kernel(physical);
    for (size_t i = 0; i < MMU_PAGE_SIZE; i++) page[i] = 0;

    uint16_t handle_count = (uint16_t)(view->header.binding_count + 2U);
    uint32_t handles_offset = sizeof(NevaStartupInfoV1);
    uint32_t strings_offset = handles_offset
        + handle_count * sizeof(NevaStartupHandleV1);
    uint32_t string_bytes = 13U + view->header.names_length;
    uint32_t total_size = strings_offset + string_bytes;
    if (handle_count > NEVA_STARTUP_MAX_HANDLES
        || string_bytes > NEVA_STARTUP_MAX_STRING_BYTES
        || total_size > MMU_PAGE_SIZE) {
        pmm_free_page(physical);
        return NEVA_STATUS_INVALID_ARGUMENT;
    }

    NevaStartupInfoV1* info = (NevaStartupInfoV1*)page;
    *info = (NevaStartupInfoV1){
        .magic = NEVA_STARTUP_INFO_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .header_size = sizeof(*info),
        .total_size = total_size,
        .generation = 1,
        .process_id = child->id,
        .domain_id = domain_id,
        .handles_offset = handles_offset,
        .strings_offset = strings_offset,
        .handle_count = handle_count,
        .string_bytes = (uint16_t)string_bytes,
        .flags = startup_flags,
        .boot_nonce = prng_next(),
        .unit_id = view->header.unit_id,
        .instance_generation = view->header.instance_generation,
    };
    NevaStartupHandleV1* records = (NevaStartupHandleV1*)(page + handles_offset);
    uint8_t* strings = page + strings_offset;
    const char process_name[] = "process";
    const char domain_name[] = "domain";
    for (uint32_t i = 0; i < sizeof(process_name) - 1U; i++) {
        strings[i] = (uint8_t)process_name[i];
    }
    for (uint32_t i = 0; i < sizeof(domain_name) - 1U; i++) {
        strings[7U + i] = (uint8_t)domain_name[i];
    }
    records[0] = (NevaStartupHandleV1){
        .handle = predicted_handles[0],
        .rights = HANDLE_RIGHT_RPC | HANDLE_RIGHT_SIGNAL
            | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_ADMIN,
        .name_offset = 0,
        .name_length = 7,
        .object_type = NEVA_OBJECT_TYPE_PROCESS,
    };
    records[1] = (NevaStartupHandleV1){
        .handle = predicted_handles[1],
        // A member may prove its owning domain when binding a service port;
        // the capability remains confined to that exact domain object.
        .rights = HANDLE_RIGHT_RPC | HANDLE_RIGHT_SIGNAL | HANDLE_RIGHT_INSPECT
            | HANDLE_RIGHT_ADMIN,
        .name_offset = 7,
        .name_length = 6,
        .object_type = NEVA_OBJECT_TYPE_SERVICE_DOMAIN,
    };
    uint32_t name_cursor = 13;
    for (uint16_t i = 0; i < view->header.binding_count; i++) {
        NevaSpawnHandleV1 binding;
        (void)service_spawn_binding_at(view, i, &binding);
        records[i + 2U] = (NevaStartupHandleV1){
            .handle = predicted_handles[i + 2U],
            .rights = transfers[i].requested_rights,
            .flags = transfers[i].handle_flags,
            .name_offset = (uint16_t)name_cursor,
            .name_length = binding.name_length,
            .object_type = binding_objects[i]->type,
        };
        for (uint16_t j = 0; j < binding.name_length; j++) {
            strings[name_cursor++] = view->bytes[binding.name_offset + j];
        }
    }

    VmAreaSpec spec = {
        .start = USER_STARTUP_INFO_BASE,
        .end = USER_STARTUP_INFO_BASE + USER_PAGE_SIZE,
        .prot = VM_PROT_READ,
        .max_prot = VM_PROT_READ,
        .map_flags = VM_MAP_PRIVATE | VM_MAP_DONTFORK,
        .attributes = VM_AREA_RESERVED,
        .kind = VM_AREA_ANONYMOUS,
        .owner_id = VM_OWNER_STARTUP_INFO,
    };
    uint64_t irq_state = vm_address_lock(&child->address_space->vm);
    NevaStatus status = vm_area_insert(&child->address_space->vm.areas, &spec);
    if (status == NEVA_STATUS_OK
        && mmu_map_page(child->address_space, USER_STARTUP_INFO_BASE, physical,
                        PTE_USER_PRIVATE_RO) < 0) {
        (void)vm_area_remove_owned(
            &child->address_space->vm.areas, USER_STARTUP_INFO_BASE,
            USER_STARTUP_INFO_BASE + USER_PAGE_SIZE, VM_AREA_ANONYMOUS,
            VM_OWNER_STARTUP_INFO);
        status = NEVA_STATUS_NO_MEMORY;
    }
    vm_address_unlock(&child->address_space->vm, irq_state);
    if (status != NEVA_STATUS_OK) pmm_free_page(physical);
    return status;
}

NevaStatus service_read_boot_image(NevaObject* object, void** output,
                                   uint32_t* output_size) {
    if (!object || object->type != NEVA_OBJECT_FILE || !output || !output_size
        || !object->vtable || !object->vtable->rpc) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaMessage size_message = { .method = FILE_RPC_SIZE };
    uint64_t size64 = object->vtable->rpc(object, &size_message);
    if (size64 == 0 || size64 > 8U * 1024U * 1024U) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint32_t size = (uint32_t)size64;
    uint8_t* bytes = (uint8_t*)kmalloc(size);
    if (!bytes) return NEVA_STATUS_NO_MEMORY;
    NevaMessage seek = { .method = FILE_RPC_SEEK, .arg0 = 0 };
    if (object->vtable->rpc(object, &seek) == (uint64_t)-1) {
        kfree(bytes);
        return NEVA_STATUS_IO;
    }
    uint32_t offset = 0;
    while (offset < size) {
        uint32_t chunk = size - offset;
        if (chunk > FILE_RPC_IO_MAX) chunk = FILE_RPC_IO_MAX;
        NevaMessage read = {
            .method = FILE_RPC_READ,
            .arg0 = (uint64_t)(uintptr_t)(bytes + offset),
            .arg1 = chunk,
        };
        uint64_t count = object->vtable->rpc(object, &read);
        if (count != chunk) {
            kfree(bytes);
            return NEVA_STATUS_IO;
        }
        offset += chunk;
    }
    *output = bytes;
    *output_size = size;
    return NEVA_STATUS_OK;
}

static int reserved_bootstrap_name(const NevaSpawnSpecView* view,
                                   const NevaSpawnHandleV1* binding) {
    const uint8_t* name = view->bytes + binding->name_offset;
    const char process[] = "process";
    const char domain[] = "domain";
    int process_match = binding->name_length == sizeof(process) - 1U;
    int domain_match = binding->name_length == sizeof(domain) - 1U;
    for (uint16_t i = 0; i < binding->name_length; i++) {
        if (process_match && name[i] != (uint8_t)process[i]) process_match = 0;
        if (domain_match && name[i] != (uint8_t)domain[i]) domain_match = 0;
    }
    return process_match || domain_match;
}

static NevaStatus factory_authorize_user(NevaProcessFactory* factory,
                                         NevaThread* caller, int claim) {
    if (!factory || !caller) return NEVA_STATUS_INVALID_ARGUMENT;
    if (!factory->user_scoped) return NEVA_STATUS_OK;
    if (caller->euid == 0) return NEVA_STATUS_ACCESS_DENIED;

    uint64_t flags = spinlock_acquire_irqsave(&factory->lock);
    NevaStatus status = NEVA_STATUS_OK;
    if (!factory->owner_bound && claim) {
        factory->owner_pid = caller->id;
        factory->owner_uid = caller->euid;
        factory->owner_bound = 1;
    } else if (factory->owner_bound
               && (factory->owner_pid != caller->id
                   || factory->owner_uid != caller->euid)) {
        status = NEVA_STATUS_ACCESS_DENIED;
    }
    spinlock_release(&factory->lock);
    spinlock_irq_restore(flags);
    return status;
}

static NevaStatus factory_spawn(NevaProcessFactory* factory,
                                const NevaMessage* message) {
    if (!message->caller || message->arg1 < sizeof(NevaSpawnSpecV1)
        || message->arg1 > NEVA_SPAWN_SPEC_MAX_BYTES) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    size_t size = (size_t)message->arg1;
    uint8_t* bytes = (uint8_t*)kmalloc(size);
    if (!bytes) return NEVA_STATUS_NO_MEMORY;
    if (copy_from_rpc(message, bytes, (uintptr_t)message->arg0, size) < 0) {
        kfree(bytes);
        return NEVA_STATUS_FAULT;
    }

    NevaSpawnSpecView view;
    NevaStatus status = service_spawn_spec_validate(bytes, size, &view);
    if (status != NEVA_STATUS_OK || view.header.binding_count > 14) {
        kfree(bytes);
        return status == NEVA_STATUS_OK ? NEVA_STATUS_LIMIT_REACHED : status;
    }

    NevaObject* executable = process_handle_acquire_typed(
        message->caller, view.header.executable_handle,
        HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC | HANDLE_RIGHT_EXECUTE
            | HANDLE_RIGHT_EXECUTE_MAP,
        NEVA_OBJECT_FILE, NULL);
    NevaObject* domain_object = process_handle_acquire_typed(
        message->caller, view.header.domain_handle, HANDLE_RIGHT_ADMIN,
        NEVA_OBJECT_SERVICE_DOMAIN, NULL);
    if (!executable || !domain_object) {
        object_release(executable);
        object_release(domain_object);
        kfree(bytes);
        return NEVA_STATUS_BAD_HANDLE;
    }
    NevaServiceDomain* domain = (NevaServiceDomain*)domain_object;
    if (domain->factory != factory) {
        object_release(executable);
        object_release(domain_object);
        kfree(bytes);
        return NEVA_STATUS_ACCESS_DENIED;
    }

    SpawnHandleTransfer transfers[NEVA_SPAWN_MAX_HANDLES] = { 0 };
    NevaObject* binding_objects[NEVA_SPAWN_MAX_HANDLES] = { 0 };
    for (uint16_t i = 0; i < view.header.binding_count; i++) {
        NevaSpawnHandleV1 binding;
        (void)service_spawn_binding_at(&view, i, &binding);
        if (reserved_bootstrap_name(&view, &binding)) {
            status = NEVA_STATUS_ALREADY_EXISTS;
            goto release_pins;
        }
        uint32_t rights = 0;
        NevaObject* object = process_handle_acquire(
            message->caller, binding.source_handle,
            binding.requested_rights | HANDLE_RIGHT_TRANSFER, &rights);
        uint32_t flags = 0;
        if (!object || process_handle_get_flags(message->caller,
                                                binding.source_handle,
                                                &flags) != NEVA_STATUS_OK
            || flags != binding.handle_flags) {
            object_release(object);
            status = NEVA_STATUS_BAD_HANDLE;
            goto release_pins;
        }
        transfers[i] = (SpawnHandleTransfer){
            .source_handle = binding.source_handle,
            .pinned_object = object,
            .requested_rights = binding.requested_rights,
            .handle_flags = binding.handle_flags,
            .move = binding.transfer == NEVA_SPAWN_TRANSFER_MOVE,
        };
        binding_objects[i] = object;
    }

    // The retained, verified BootBundle file already owns immutable bytes.
    // Borrow them rather than imposing the contiguous heap limit on boot ELFs.
    const void* image = NULL;
    void* snapshot = NULL;
    uint32_t image_size = 0;
    if (boot_bundle_executable_view(executable, &image, &image_size) == 0) {
        status = NEVA_STATUS_OK;
    } else {
        status = service_read_boot_image(executable, &snapshot, &image_size);
        image = snapshot;
    }
    if (status != NEVA_STATUS_OK) goto release_pins;
    status = factory_authorize_user(factory, message->caller, 1);
    if (status != NEVA_STATUS_OK) {
        kfree(snapshot);
        goto release_pins;
    }
    if (scheduler_reserve_thread() < 0) {
        kfree(snapshot);
        status = NEVA_STATUS_LIMIT_REACHED;
        goto release_pins;
    }

    NevaThread* child = NULL;
    status = process_construct_capability(
        image, image_size, bytes + view.header.arguments_offset,
        view.header.arguments_length, view.header.argument_count,
        message->caller, &child);
    kfree(snapshot);
    if (status != NEVA_STATUS_OK) {
        scheduler_cancel_thread_reservation();
        goto release_pins;
    }
    child->capability_sandboxed = 1;
    child->parent_pid = message->caller->id;

    uint32_t child_handle_count = (uint32_t)view.header.binding_count + 2U;
    neva_handle_t predicted[NEVA_STARTUP_MAX_HANDLES] = { 0 };
    predicted[0] = view.header.binding_count + 1U;
    predicted[1] = view.header.binding_count + 2U;
    for (uint16_t i = 0; i < view.header.binding_count; i++) {
        predicted[i + 2U] = i + 1U;
    }
    status = map_startup_page(child, &view, transfers, binding_objects,
                              predicted, domain->domain_id, 0);
    if (status != NEVA_STATUS_OK) {
        scheduler_cancel_thread_reservation();
        process_destroy_unpublished(child);
        goto release_pins;
    }

    VmQuota child_quota;
    vm_quota_snapshot(&child->address_space->vm, &child_quota);
    status = domain_reserve_process(domain, &child_quota, child_handle_count);
    if (status != NEVA_STATUS_OK) {
        scheduler_cancel_thread_reservation();
        process_destroy_unpublished(child);
        goto release_pins;
    }

    NevaProcessObject* process = process_object_create(
        child, domain, (view.header.flags & NEVA_SPAWN_FLAG_START_SUSPENDED)
                           ? NEVA_PROCESS_SUSPENDED : NEVA_PROCESS_RUNNING);
    if (!process) {
        domain_release_reservation(domain, &child_quota, child_handle_count,
                                   child->id);
        scheduler_cancel_thread_reservation();
        process_destroy_unpublished(child);
        status = NEVA_STATUS_NO_MEMORY;
        goto release_pins;
    }
    process->parent_process_id = message->caller->id;
    process->reserved_quota = child_quota;
    process->reserved_handles = child_handle_count;

    neva_handle_t child_handles[NEVA_STARTUP_MAX_HANDLES] = { 0 };
    neva_handle_t caller_process = NEVA_INVALID_HANDLE;
    status = process_handle_commit_spawn(
        message->caller, child, &process->base, &domain->base, transfers,
        view.header.binding_count, child_handles, &caller_process);
    if (status != NEVA_STATUS_OK) {
        domain_release_reservation(domain, &child_quota, child_handle_count,
                                   child->id);
        scheduler_cancel_thread_reservation();
        process_destroy_unpublished(child);
        process_destroy(&process->base);
        goto release_pins;
    }
    for (uint16_t i = 0; i < child_handle_count; i++) {
        if (child_handles[i] != predicted[i]) {
            status = NEVA_STATUS_BAD_STATE;
            goto release_pins;
        }
    }

    object_acquire(&process->base); // Scheduler lifecycle ownership.
    child->service_process = process;
    child->service_domain = domain;
    child->intrinsic_process_handle = child_handles[0];
    if (domain_publish_member(domain, child->id) < 0) {
        status = NEVA_STATUS_BAD_STATE;
        goto release_pins;
    }
    vm_quota_set_parent(&child->address_space->vm, domain,
                        domain_quota_charge, domain_quota_release);
    // Address-space teardown releases the live aggregate charges. Only the
    // process and handle reservation remain for lifecycle teardown.
    process->reserved_quota = (VmQuota){ 0 };
    status = process_publish_capability(
        child, (view.header.flags & NEVA_SPAWN_FLAG_START_SUSPENDED) != 0);
    if (status == NEVA_STATUS_OK) status = (NevaStatus)caller_process;

release_pins:
    for (uint16_t i = 0; i < view.header.binding_count; i++) {
        object_release(binding_objects[i]);
    }
    object_release(executable);
    object_release(domain_object);
    kfree(bytes);
    (void)factory;
    return status;
}

static int job_control_create_valid(const NevaJobControlCreateV1* create) {
    return create && create->magic == NEVA_JOB_CONTROL_CREATE_MAGIC
        && create->version == NEVA_JOB_CONTROL_ABI_VERSION
        && create->size == sizeof(*create) && create->flags == 0
        && create->max_groups > 0
        && create->max_groups <= NEVA_JOB_CONTROL_MAX_GROUPS
        && create->max_members > 0
        && create->max_members <= NEVA_PROCESS_GROUP_MAX_MEMBERS
        && create->reserved0 == 0 && create->reserved1 == 0;
}

static uint64_t factory_create_job_control(const NevaMessage* message) {
    if (!message || !message->caller
        || !service_runtime_is_bootstrap_init(message->caller)) {
        return (uint64_t)(int64_t)NEVA_STATUS_ACCESS_DENIED;
    }
    if (message->arg1 != sizeof(NevaJobControlCreateV1)) {
        return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaJobControlCreateV1 create;
    if (copy_from_rpc(message, &create, (uintptr_t)message->arg0,
                      sizeof(create)) < 0) {
        return (uint64_t)(int64_t)NEVA_STATUS_FAULT;
    }
    if (!job_control_create_valid(&create)) {
        return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaJobControl* job = (NevaJobControl*)kmalloc(sizeof(*job));
    if (!job) return (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
    object_init_typed(&job->base, &job_control_vtable,
                      NEVA_OBJECT_JOB_CONTROL);
    job->job_control_id = next_nonzero(&g_next_job_control_id);
    job->generation = next_nonzero(&g_next_job_control_generation);
    job->manager_process_id = g_bootstrap_init_process->process_id;
    job->manager_process_generation = g_bootstrap_init_process->generation;
    job->max_groups = create.max_groups;
    job->max_members = create.max_members;
    neva_handle_t handle = process_handle_register(
        message->caller, &job->base,
        HANDLE_RIGHT_RPC | HANDLE_RIGHT_ADMIN | HANDLE_RIGHT_INSPECT
            | HANDLE_RIGHT_TRANSFER);
    if (handle == NEVA_INVALID_HANDLE) {
        job_control_destroy(&job->base);
        return (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
    }
    return handle;
}

static int group_create_valid(const NevaProcessGroupCreateV1* create) {
    return create && create->magic == NEVA_PROCESS_GROUP_CREATE_MAGIC
        && create->version == NEVA_JOB_CONTROL_ABI_VERSION
        && create->size == sizeof(*create)
        && create->leader_process_handle != NEVA_INVALID_HANDLE
        && create->flags == 0 && create->session_id != 0
        && create->reserved[0] == 0 && create->reserved[1] == 0;
}

static int group_member_valid(const NevaProcessGroupMemberV1* member) {
    return member && member->magic == NEVA_PROCESS_GROUP_MEMBER_MAGIC
        && member->version == NEVA_JOB_CONTROL_ABI_VERSION
        && member->size == sizeof(*member)
        && member->process_handle != NEVA_INVALID_HANDLE
        && member->group_handle != NEVA_INVALID_HANDLE
        && member->expected_process_generation != 0
        && member->expected_group_generation != 0 && member->flags == 0
        && member->reserved0 == 0 && member->reserved[0] == 0
        && member->reserved[1] == 0;
}

static int process_state_live(uint32_t state) {
    return state != NEVA_PROCESS_TERMINATING
        && state != NEVA_PROCESS_EXITED;
}

typedef struct {
    uint32_t count;
    NevaProcessObject* members[NEVA_PROCESS_GROUP_MAX_MEMBERS];
} OrphanNotice;

static int group_orphaned_locked(NevaJobControl* job, NevaProcessGroup* group) {
    for (uint32_t i = 0; i < group->member_count; i++) {
        NevaProcessObject* member = group->members[i];
        uint32_t parent_pid = member->parent_process_id;
        for (uint32_t j = 0; j < job->group_count; j++) {
            NevaProcessGroup* parents = job->groups[j];
            if (parents == group || parents->session_id != group->session_id) continue;
            for (uint32_t k = 0; k < parents->member_count; k++) {
                NevaProcessObject* parent = parents->members[k];
                if (parent->process_id != parent_pid) continue;
                uint64_t flags = spinlock_acquire_irqsave(&parent->lock);
                int live = process_state_live(parent->state);
                spinlock_release(&parent->lock);
                spinlock_irq_restore(flags);
                if (live) return 0;
            }
        }
    }
    return 1;
}

// Membership is protected by JobControl; state observations take Process
// locks. Scheduler notifications and final releases happen after both locks.
static void job_collect_orphans_locked(NevaJobControl* job, OrphanNotice* notice) {
    // A concurrent exit after this store leaves dirty set for the next
    // observer; clearing at the end could erase that lifecycle transition.
    __atomic_store_n(&job->orphan_dirty, 0, __ATOMIC_RELEASE);
    for (uint32_t i = 0; i < job->group_count; i++) {
        NevaProcessGroup* group = job->groups[i];
        int orphaned = group_orphaned_locked(job, group);
        int became_orphaned = orphaned && !(group->flags & NEVA_PROCESS_GROUP_FLAG_ORPHANED);
        group->flags = orphaned ? NEVA_PROCESS_GROUP_FLAG_ORPHANED : 0;
        int stopped = 0;
        for (uint32_t j = 0; j < group->member_count; j++) {
            NevaProcessObject* member = group->members[j];
            uint64_t flags = spinlock_acquire_irqsave(&member->lock);
            stopped |= member->state == NEVA_PROCESS_STOPPED;
            if (member->thread) __atomic_store_n(&member->thread->service_group_orphaned,
                                                 orphaned, __ATOMIC_RELEASE);
            spinlock_release(&member->lock);
            spinlock_irq_restore(flags);
        }
        if (!became_orphaned || !stopped) continue;
        for (uint32_t j = 0; j < group->member_count; j++) {
            // Groups partition at most max_members Processes in this job.
            KASSERT(notice->count < NEVA_PROCESS_GROUP_MAX_MEMBERS, "orphan notice overflow");
            notice->members[notice->count++] = (NevaProcessObject*)object_acquire(&group->members[j]->base);
        }
    }
}

static void job_refresh_orphans(NevaJobControl* job) {
    if (!job || !__atomic_load_n(&job->orphan_dirty, __ATOMIC_ACQUIRE)) return;
    OrphanNotice notice = { 0 };
    uint64_t flags = spinlock_acquire_irqsave(&job->lock);
    if (__atomic_load_n(&job->orphan_dirty, __ATOMIC_ACQUIRE)) job_collect_orphans_locked(job, &notice);
    spinlock_release(&job->lock);
    spinlock_irq_restore(flags);
    // Retained Process identities select the membership at the orphaning
    // transition, even if a member changes group before signal delivery.
    for (uint32_t i = 0; i < notice.count; i++) {
        NevaProcessObject* process = notice.members[i];
        NevaThread* thread = scheduler_find_by_pid(process->process_id);
        if (thread && service_process_generation(thread) == process->generation) {
            scheduler_signal_orphaned(thread);
        }
        if (thread) scheduler_thread_release(thread);
    }
    for (uint32_t i = 0; i < notice.count; i++) object_release(&notice.members[i]->base);
}

static void group_remove_from_job_locked(NevaJobControl* job,
                                         NevaProcessGroup* group) {
    for (uint32_t i = 0; i < job->group_count; i++) {
        if (job->groups[i] != group) continue;
        for (uint32_t j = i + 1U; j < job->group_count; j++) {
            job->groups[j - 1U] = job->groups[j];
        }
        job->groups[--job->group_count] = NULL;
        __atomic_store_n(&job->orphan_dirty, 1, __ATOMIC_RELEASE);
        // Group objects are never reused. Preserve their identity for retained
        // wait selectors after the last member exits; retired gates mutation.
        group->retired = 1;
        group->state_sequence++;
        if (group->state_sequence == 0) group->state_sequence = 1;
        break;
    }
}

static NevaStatus group_attach_locked(NevaJobControl* job,
                                      NevaProcessGroup* group,
                                      NevaProcessObject* process,
                                      uint32_t process_flags) {
    uint64_t process_irq = spinlock_acquire_irqsave(&process->lock);
    NevaStatus status = NEVA_STATUS_OK;
    if (job->terminating || group->retired || group->job_control != job
        || !process_state_live(process->state)) {
        status = NEVA_STATUS_BAD_STATE;
    } else if (process->generation == 0
               || process->job_group || process->job_control_id != 0) {
        status = NEVA_STATUS_ALREADY_EXISTS;
    } else if (process->established_session_id != 0
               && process->established_session_id != group->session_id) {
        status = NEVA_STATUS_ACCESS_DENIED;
    } else if (group->member_count >= job->max_members
               || job->member_count >= job->max_members) {
        status = NEVA_STATUS_LIMIT_REACHED;
    } else {
        group->members[group->member_count++] = process;
        job->member_count++;
        group->state_sequence++;
        if (group->state_sequence == 0) group->state_sequence = 1;
        process->job_group = group;
        process->job_control_id = job->job_control_id;
        process->session_id = group->session_id;
        process->established_session_id = group->session_id;
        process->process_group_id = group->process_group_id;
        process->process_group_generation = group->generation;
        process->job_flags = NEVA_PROCESS_JOB_FLAG_ATTACHED | process_flags;
        __atomic_store_n(&job->orphan_dirty, 1, __ATOMIC_RELEASE);
        if (process->thread) {
            process->thread->service_process_group_id = group->process_group_id;
            process->thread->service_process_group_generation = group->generation;
        }
    }
    spinlock_release(&process->lock);
    spinlock_irq_restore(process_irq);
    return status;
}

static uint64_t job_control_create_group(NevaJobControl* job,
                                         const NevaMessage* message) {
    if (message->arg1 != sizeof(NevaProcessGroupCreateV1)) {
        return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaProcessGroupCreateV1 create;
    if (copy_from_rpc(message, &create, (uintptr_t)message->arg0,
                      sizeof(create)) < 0) {
        return (uint64_t)(int64_t)NEVA_STATUS_FAULT;
    }
    if (!group_create_valid(&create)) {
        return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaObject* object = process_handle_acquire_typed(
        message->caller, create.leader_process_handle, HANDLE_RIGHT_ADMIN,
        NEVA_OBJECT_PROCESS, NULL);
    if (!object) return (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
    NevaProcessObject* leader = (NevaProcessObject*)object;
    NevaEvent* event = event_create(0, UINT64_MAX);
    NevaProcessGroup* group = (NevaProcessGroup*)kmalloc(sizeof(*group));
    if (!event || !group) {
        if (event) event->base.vtable->destroy(&event->base);
        if (group) kfree(group);
        object_release(object);
        return (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
    }
    object_init_typed(&group->base, &process_group_vtable,
                      NEVA_OBJECT_PROCESS_GROUP);
    object_acquire(&event->base);
    group->state_event = event;
    group->job_control = job;
    object_acquire(&job->base); // Group lifecycle ownership.
    group->job_control_id = job->job_control_id;
    group->session_id = create.session_id;
    group->process_group_id = next_nonzero(&g_next_process_group_id);
    group->generation = next_nonzero(&g_next_process_group_generation);
    group->state_sequence = 1;
    group->leader_process_id = leader->process_id;
    group->leader_process_generation = leader->generation;

    neva_handle_t handle = process_handle_register(
        message->caller, &group->base,
        HANDLE_RIGHT_RPC | HANDLE_RIGHT_ADMIN | HANDLE_RIGHT_INSPECT
            | HANDLE_RIGHT_SIGNAL | HANDLE_RIGHT_TRANSFER);
    if (handle == NEVA_INVALID_HANDLE) {
        process_group_destroy(&group->base);
        object_release(object);
        return (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
    }

    object_acquire(&leader->base); // Prepared group membership ownership.
    object_acquire(&group->base);  // Prepared Process membership ownership.
    object_acquire(&group->base);  // Prepared Job registry ownership.

    uint64_t flags = spinlock_acquire_irqsave(&job->lock);
    NevaStatus status = NEVA_STATUS_OK;
    uint32_t leader_flags = NEVA_PROCESS_JOB_FLAG_GROUP_LEADER;
    if (job->terminating || job->group_count >= job->max_groups) {
        status = NEVA_STATUS_LIMIT_REACHED;
    } else {
        int session_exists = 0;
        for (uint32_t i = 0; i < job->group_count; i++) {
            if (job->groups[i]->session_id == create.session_id) {
                session_exists = 1;
                group->session_leader_process_id = job->groups[i]->session_leader_process_id;
                break;
            }
        }
        if (!session_exists) {
            leader_flags |= NEVA_PROCESS_JOB_FLAG_SESSION_LEADER;
            group->session_leader_process_id = leader->process_id;
        }
        status = group_attach_locked(job, group, leader, leader_flags);
        if (status == NEVA_STATUS_OK) {
            job->groups[job->group_count++] = group;
        }
    }
    spinlock_release(&job->lock);
    spinlock_irq_restore(flags);
    object_release(object);
    if (status != NEVA_STATUS_OK) {
        object_release(&leader->base);
        object_release(&group->base);
        object_release(&group->base);
        (void)process_handle_release(message->caller, handle);
        return (uint64_t)(int64_t)status;
    }
    job_refresh_orphans(job);
    (void)event_signal(group->state_event, 1);
    return handle;
}

// A membership may now move while another CPU inspects it. Pin under the
// Process lock; the group keeps its JobControl alive until the pin is released.
static NevaProcessGroup* process_group_pin(NevaProcessObject* process) {
    uint64_t flags = spinlock_acquire_irqsave(&process->lock);
    NevaProcessGroup* group = process->job_group;
    if (group) object_acquire(&group->base);
    spinlock_release(&process->lock);
    spinlock_irq_restore(flags);
    return group;
}

void service_process_refresh_job_control(NevaThread* thread) {
    if (!thread || !thread->service_process) return;
    NevaProcessGroup* group = process_group_pin(thread->service_process);
    if (!group) return;
    job_refresh_orphans(group->job_control);
    object_release(&group->base);
}

static NevaProcessGroup* process_group_prepare(NevaJobControl* job,
                                              NevaProcessObject* leader) {
    NevaEvent* event = event_create(0, UINT64_MAX);
    NevaProcessGroup* group = (NevaProcessGroup*)kmalloc(sizeof(*group));
    if (!event || !group) {
        if (event) event->base.vtable->destroy(&event->base);
        if (group) kfree(group);
        return NULL;
    }
    object_init_typed(&group->base, &process_group_vtable, NEVA_OBJECT_PROCESS_GROUP);
    object_acquire(&group->base); // Unpublished transaction ownership.
    object_acquire(&event->base);
    object_acquire(&job->base);
    group->state_event = event;
    group->job_control = job;
    group->job_control_id = job->job_control_id;
    group->process_group_id = next_nonzero(&g_next_process_group_id);
    group->generation = next_nonzero(&g_next_process_group_generation);
    group->state_sequence = 1;
    group->leader_process_id = leader->process_id;
    group->leader_process_generation = leader->generation;
    return group;
}

// Called with JobControl then target Process locked. No allocation, scheduler
// calls or final releases occur here. A refused move leaves both groups intact.
static NevaStatus process_group_move_locked(NevaJobControl* job, NevaProcessObject* process,
                                            NevaThread* caller, uint32_t pgid, int new_session,
                                            NevaProcessGroup* prepared,
                                            NevaProcessGroup** old_out,
                                            NevaProcessGroup** new_out,
                                            NevaProcessGroup** retired_out) {
    NevaProcessGroup* old = process->job_group;
    if (!old || old->job_control != job || old->retired || job->terminating
        || !process_state_live(process->state)) return NEVA_STATUS_NOT_FOUND;
    if (caller->id != process->process_id) {
        if (new_session || process->parent_process_id != caller->id
            || !caller->service_process) return NEVA_STATUS_ACCESS_DENIED;
        NevaProcessObject* parent = caller->service_process;
        uint64_t flags = spinlock_acquire_irqsave(&parent->lock);
        int same_session = parent->job_group && parent->job_group->job_control == job
            && parent->session_id == process->session_id;
        spinlock_release(&parent->lock);
        spinlock_irq_restore(flags);
        if (!same_session) return NEVA_STATUS_ACCESS_DENIED;
        if (process->exec_committed) return NEVA_STATUS_BUSY;
    }
    if (process->job_flags & NEVA_PROCESS_JOB_FLAG_SESSION_LEADER) {
        return NEVA_STATUS_ACCESS_DENIED;
    }
    NevaProcessGroup* target = NULL;
    for (uint32_t i = 0; i < job->group_count; i++) {
        NevaProcessGroup* group = job->groups[i];
        if (new_session && group->leader_process_id == process->process_id) {
            return NEVA_STATUS_ACCESS_DENIED;
        }
        if (!new_session && group->leader_process_id == pgid) target = group;
    }
    if (target && target->session_id != old->session_id) return NEVA_STATUS_ACCESS_DENIED;
    if (target == old) return NEVA_STATUS_OK;
    if (!target) {
        if (!new_session && pgid != process->process_id) return NEVA_STATUS_ACCESS_DENIED;
        if (job->group_count >= job->max_groups && old->member_count != 1) {
            return NEVA_STATUS_LIMIT_REACHED;
        }
        if (!prepared) return NEVA_STATUS_NO_MEMORY;
        target = prepared;
    } else if (target->member_count >= job->max_members) {
        return NEVA_STATUS_LIMIT_REACHED;
    }
    uint32_t index = 0;
    while (index < old->member_count && old->members[index] != process) index++;
    if (index == old->member_count) return NEVA_STATUS_BAD_STATE;

    if (target == prepared) {
        target->session_id = new_session
            ? (1ULL << 63) | next_nonzero(&g_next_session_identity) : old->session_id;
        target->session_leader_process_id = new_session
            ? process->process_id : old->session_leader_process_id;
    }
    // The Process's membership reference transfers between member arrays.
    // Only its reference to the selected group needs a new owner.
    object_acquire(&target->base);
    for (uint32_t i = index + 1; i < old->member_count; i++) old->members[i - 1] = old->members[i];
    old->members[--old->member_count] = NULL;
    old->state_sequence++;
    if (old->member_count == 0) {
        group_remove_from_job_locked(job, old);
        *retired_out = old;
    }
    if (target == prepared) {
        object_acquire(&target->base); // Registry ownership, after admission.
        job->groups[job->group_count++] = target;
    }
    target->members[target->member_count++] = process;
    target->state_sequence++;
    process->job_group = target;
    process->session_id = target->session_id;
    process->established_session_id = target->session_id;
    process->process_group_id = target->process_group_id;
    process->process_group_generation = target->generation;
    process->job_flags = NEVA_PROCESS_JOB_FLAG_ATTACHED
        | (target->leader_process_id == process->process_id ? NEVA_PROCESS_JOB_FLAG_GROUP_LEADER : 0)
        | (new_session ? NEVA_PROCESS_JOB_FLAG_SESSION_LEADER : 0);
    if (process->thread) {
        process->thread->service_process_group_id = target->process_group_id;
        process->thread->service_process_group_generation = target->generation;
    }
    __atomic_store_n(&job->orphan_dirty, 1, __ATOMIC_RELEASE);
    *old_out = old;
    *new_out = target;
    object_acquire(&target->base); // Post-unlock notification pin.
    return NEVA_STATUS_OK;
}

static uint64_t process_change_group(NevaProcessObject* process, const NevaMessage* message,
                                     int new_session) {
    if (message->arg0 > INT32_MAX || message->arg1 || message->arg2
        || (new_session && message->arg0)) return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
    NevaProcessGroup* pinned = process_group_pin(process);
    if (!pinned) return (uint64_t)(int64_t)NEVA_STATUS_NOT_FOUND;
    NevaJobControl* job = pinned->job_control;
    NevaProcessGroup* prepared = NULL;
    NevaProcessGroup* old = NULL;
    NevaProcessGroup* target = NULL;
    NevaProcessGroup* retired = NULL;
    NevaStatus status;
    for (unsigned int attempt = 0; ; attempt++) {
        uint64_t flags = spinlock_acquire_irqsave(&job->lock);
        uint64_t process_flags = spinlock_acquire_irqsave(&process->lock);
        status = process_group_move_locked(job, process, message->caller,
            message->arg0 ? (uint32_t)message->arg0 : process->process_id, new_session,
            prepared, &old, &target, &retired);
        spinlock_release(&process->lock);
        spinlock_irq_restore(process_flags);
        spinlock_release(&job->lock);
        spinlock_irq_restore(flags);
        if (status != NEVA_STATUS_NO_MEMORY || attempt != 0) break;
        prepared = process_group_prepare(job, process);
        if (!prepared) break;
    }
    job_refresh_orphans(job);
    if (target) {
        (void)event_signal(old->state_event, 1);
        (void)event_signal(target->state_event, 1);
        object_release(&old->base); // Replaced Process membership ownership.
        object_release(&target->base); // Notification pin.
    }
    if (retired) object_release(&retired->base);
    if (prepared) object_release(&prepared->base);
    object_release(&pinned->base);
    return status == NEVA_STATUS_OK && new_session
        ? process->process_id : (uint64_t)(int64_t)status;
}

static uint64_t job_control_change_member(NevaJobControl* job,
                                          const NevaMessage* message,
                                          int joining) {
    if (message->arg1 != sizeof(NevaProcessGroupMemberV1)) {
        return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaProcessGroupMemberV1 member;
    if (copy_from_rpc(message, &member, (uintptr_t)message->arg0,
                      sizeof(member)) < 0) {
        return (uint64_t)(int64_t)NEVA_STATUS_FAULT;
    }
    if (!group_member_valid(&member)) {
        return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaObject* process_object = process_handle_acquire_typed(
        message->caller, member.process_handle, HANDLE_RIGHT_ADMIN,
        NEVA_OBJECT_PROCESS, NULL);
    NevaObject* group_object = process_handle_acquire_typed(
        message->caller, member.group_handle, HANDLE_RIGHT_ADMIN,
        NEVA_OBJECT_PROCESS_GROUP, NULL);
    if (!process_object || !group_object) {
        object_release(process_object);
        object_release(group_object);
        return (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
    }
    NevaProcessObject* process = (NevaProcessObject*)process_object;
    NevaProcessGroup* group = (NevaProcessGroup*)group_object;
    if (joining) {
        object_acquire(&process->base); // Prepared group membership ownership.
        object_acquire(&group->base);   // Prepared Process membership ownership.
    }
    NevaProcessObject* release_process = NULL;
    NevaProcessGroup* release_group = NULL;
    NevaProcessGroup* release_registry = NULL;
    uint64_t flags = spinlock_acquire_irqsave(&job->lock);
    NevaStatus status = NEVA_STATUS_OK;
    if (job->terminating || group->job_control != job || group->retired) {
        status = NEVA_STATUS_STALE;
    } else if (process->generation != member.expected_process_generation
               || group->generation != member.expected_group_generation) {
        status = NEVA_STATUS_STALE;
    } else if (joining) {
        status = group_attach_locked(job, group, process, 0);
    } else {
        uint64_t process_irq = spinlock_acquire_irqsave(&process->lock);
        if (process->job_group != group) {
            status = NEVA_STATUS_NOT_FOUND;
        } else if ((process->job_flags & (NEVA_PROCESS_JOB_FLAG_GROUP_LEADER
                                         | NEVA_PROCESS_JOB_FLAG_SESSION_LEADER))
                       != 0
                   && group->member_count > 1) {
            status = NEVA_STATUS_BAD_STATE;
        } else {
            uint32_t index = group->member_count;
            for (uint32_t i = 0; i < group->member_count; i++) {
                if (group->members[i] == process) { index = i; break; }
            }
            if (index == group->member_count) {
                status = NEVA_STATUS_BAD_STATE;
            } else {
                for (uint32_t i = index + 1U; i < group->member_count; i++) {
                    group->members[i - 1U] = group->members[i];
                }
                group->members[--group->member_count] = NULL;
                if (job->member_count > 0) job->member_count--;
                group->state_sequence++;
                if (group->state_sequence == 0) group->state_sequence = 1;
                process->job_group = NULL;
                process->job_control_id = 0;
                process->session_id = 0;
                process->process_group_id = 0;
                process->process_group_generation = 0;
                process->job_flags = 0;
                __atomic_store_n(&job->orphan_dirty, 1, __ATOMIC_RELEASE);
                release_process = process;
                release_group = group;
                if (group->member_count == 0) {
                    group_remove_from_job_locked(job, group);
                    release_registry = group;
                }
            }
        }
        spinlock_release(&process->lock);
        spinlock_irq_restore(process_irq);
    }
    spinlock_release(&job->lock);
    spinlock_irq_restore(flags);
    job_refresh_orphans(job);
    if (status == NEVA_STATUS_OK) (void)event_signal(group->state_event, 1);
    if (joining && status != NEVA_STATUS_OK) {
        object_release(&process->base);
        object_release(&group->base);
    }
    if (release_process) object_release(&release_process->base);
    if (release_group) object_release(&release_group->base);
    if (release_registry) object_release(&release_registry->base);
    object_release(process_object);
    object_release(group_object);
    return (uint64_t)(int64_t)status;
}

static uint64_t job_control_enumerate(NevaJobControl* job,
                                      const NevaMessage* message) {
    if (message->arg1 != sizeof(NevaJobControlEnumerateV1)) {
        return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaJobControlEnumerateV1 request;
    if (copy_from_rpc(message, &request, (uintptr_t)message->arg0,
                      sizeof(request)) < 0) {
        return (uint64_t)(int64_t)NEVA_STATUS_FAULT;
    }
    if (request.magic != NEVA_JOB_CONTROL_ENUMERATE_MAGIC
        || request.version != NEVA_JOB_CONTROL_ABI_VERSION
        || request.size != sizeof(request) || request.entries_address == 0
        || request.capacity > NEVA_PROCESS_GROUP_MAX_MEMBERS
        || request.count != 0 || request.flags != 0 || request.reserved0 != 0
        || request.reserved[0] != 0 || request.reserved[1] != 0) {
        return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
    }

    NevaProcessGroup* groups[NEVA_PROCESS_GROUP_MAX_MEMBERS] = { 0 };
    NevaProcessObject* processes[NEVA_PROCESS_GROUP_MAX_MEMBERS] = { 0 };
    NevaJobControlEnumerateEntryV1 entries[NEVA_PROCESS_GROUP_MAX_MEMBERS] = { 0 };
    uint32_t count = 0;
    uint64_t flags = spinlock_acquire_irqsave(&job->lock);
    if (job->terminating) {
        spinlock_release(&job->lock);
        spinlock_irq_restore(flags);
        return (uint64_t)(int64_t)NEVA_STATUS_BAD_STATE;
    }
    for (uint32_t i = 0; i < job->group_count; i++) {
        NevaProcessGroup* group = job->groups[i];
        for (uint32_t j = 0; j < group->member_count; j++) {
            if (count >= NEVA_PROCESS_GROUP_MAX_MEMBERS) break;
            NevaProcessObject* process = group->members[j];
            groups[count] = (NevaProcessGroup*)object_acquire(&group->base);
            processes[count] = (NevaProcessObject*)object_acquire(&process->base);
            entries[count] = (NevaJobControlEnumerateEntryV1){
                .process_group_id = group->process_group_id,
                .process_group_generation = group->generation,
                .process_id = process->process_id,
                .process_generation = process->generation,
                .flags = process->job_flags,
            };
            count++;
        }
    }
    spinlock_release(&job->lock);
    spinlock_irq_restore(flags);
    if (request.capacity < count) {
        for (uint32_t i = 0; i < count; i++) {
            object_release(&groups[i]->base);
            object_release(&processes[i]->base);
        }
        return (uint64_t)(int64_t)NEVA_STATUS_LIMIT_REACHED;
    }

    NevaStatus status = NEVA_STATUS_OK;
    uint32_t published = 0;
    for (; published < count; published++) {
        entries[published].group_handle = process_handle_register(
            message->caller, &groups[published]->base,
            HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT);
        entries[published].process_handle = process_handle_register(
            message->caller, &processes[published]->base,
            HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT);
        if (!entries[published].group_handle
            || !entries[published].process_handle) {
            status = NEVA_STATUS_NO_MEMORY;
            if (entries[published].group_handle) {
                (void)process_handle_release(
                    message->caller, entries[published].group_handle);
                entries[published].group_handle = 0;
            }
            break;
        }
    }
    if (status == NEVA_STATUS_OK
        && copy_to_rpc(message, (uintptr_t)request.entries_address, entries,
                       count * sizeof(entries[0])) < 0) {
        status = NEVA_STATUS_FAULT;
    }
    request.count = count;
    if (status == NEVA_STATUS_OK
        && copy_to_rpc(message, (uintptr_t)message->arg0, &request,
                       sizeof(request)) < 0) {
        status = NEVA_STATUS_FAULT;
    }
    if (status != NEVA_STATUS_OK) {
        for (uint32_t i = 0; i < published; i++) {
            (void)process_handle_release(message->caller,
                                         entries[i].group_handle);
            (void)process_handle_release(message->caller,
                                         entries[i].process_handle);
        }
    }
    for (uint32_t i = 0; i < count; i++) {
        object_release(&groups[i]->base);
        object_release(&processes[i]->base);
    }
    return (uint64_t)(int64_t)status;
}

static uint64_t job_control_rpc(NevaObject* object,
                                const NevaMessage* message) {
    NevaJobControl* job = (NevaJobControl*)object;
    if (!message || !message->caller) {
        return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (message->method == JOB_CONTROL_RPC_QUERY) {
        if (message->arg1 != sizeof(NevaJobControlInfoV1)
            || message->arg2 != 0) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaJobControlInfoV1 info;
        uint64_t flags = spinlock_acquire_irqsave(&job->lock);
        info = (NevaJobControlInfoV1){
            .magic = NEVA_JOB_CONTROL_INFO_MAGIC,
            .version = NEVA_JOB_CONTROL_ABI_VERSION,
            .size = sizeof(info),
            .job_control_id = job->job_control_id,
            .generation = job->generation,
            .manager_process_id = job->manager_process_id,
            .manager_process_generation = job->manager_process_generation,
            .group_count = job->group_count,
            .member_count = job->member_count,
        };
        spinlock_release(&job->lock);
        spinlock_irq_restore(flags);
        return copy_to_rpc(message, (uintptr_t)message->arg0, &info,
                           sizeof(info)) < 0
            ? (uint64_t)(int64_t)NEVA_STATUS_FAULT : NEVA_STATUS_OK;
    }
    if (message->method == JOB_CONTROL_RPC_CREATE_GROUP) {
        return job_control_create_group(job, message);
    }
    if (message->method == JOB_CONTROL_RPC_JOIN) {
        return job_control_change_member(job, message, 1);
    }
    if (message->method == JOB_CONTROL_RPC_LEAVE) {
        return job_control_change_member(job, message, 0);
    }
    if (message->method == JOB_CONTROL_RPC_ENUMERATE) {
        return job_control_enumerate(job, message);
    }
    if (message->method == JOB_CONTROL_RPC_REGISTER_MANAGER_PORT) {
        if (message->arg0 == 0 || message->arg1 == 0 || message->arg2 != 0) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaObject* port_object = process_handle_acquire_typed(
            message->caller, (neva_handle_t)message->arg0,
            HANDLE_RIGHT_ADMIN, NEVA_OBJECT_SERVICE_PORT, NULL);
        if (!port_object) {
            return (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
        }
        NevaServicePort* port = (NevaServicePort*)port_object;
        if (port->interface_id != message->arg1) {
            object_release(port_object);
            return (uint64_t)(int64_t)NEVA_STATUS_ACCESS_DENIED;
        }
        uint64_t flags = spinlock_acquire_irqsave(&job->lock);
        NevaStatus status = !job->manager_port
            ? NEVA_STATUS_OK
            : job->manager_port == port ? NEVA_STATUS_ALREADY_EXISTS
                                       : NEVA_STATUS_BAD_STATE;
        if (status == NEVA_STATUS_OK) job->manager_port = port;
        spinlock_release(&job->lock);
        spinlock_irq_restore(flags);
        if (status != NEVA_STATUS_OK) object_release(port_object);
        return (uint64_t)(int64_t)status;
    }
    if (message->method == JOB_CONTROL_RPC_DUP_MANAGER_PORT) {
        if (message->arg0 != 0 || message->arg1 != 0 || message->arg2 != 0) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        uint64_t flags = spinlock_acquire_irqsave(&job->lock);
        NevaServicePort* port = job->manager_port;
        spinlock_release(&job->lock);
        spinlock_irq_restore(flags);
        if (!port) return (uint64_t)(int64_t)NEVA_STATUS_NOT_FOUND;
        neva_handle_t handle = process_handle_register(
            message->caller, &port->base,
            HANDLE_RIGHT_RPC | HANDLE_RIGHT_ADMIN | HANDLE_RIGHT_INSPECT);
        return handle ? handle : (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
    }
    if (message->method == JOB_CONTROL_RPC_RECOVER_GROUP) {
        if (message->arg0 == 0 || message->arg1 == 0 || message->arg2 != 0) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaObject* group_object = process_handle_acquire_typed(
            message->caller, (neva_handle_t)message->arg0,
            HANDLE_RIGHT_INSPECT, NEVA_OBJECT_PROCESS_GROUP, NULL);
        if (!group_object) {
            return (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
        }
        NevaProcessGroup* group = (NevaProcessGroup*)group_object;
        uint64_t flags = spinlock_acquire_irqsave(&job->lock);
        int valid = !job->terminating && !group->retired
            && group->job_control == job
            && group->generation == (uint32_t)message->arg1;
        spinlock_release(&job->lock);
        spinlock_irq_restore(flags);
        if (!valid) {
            object_release(group_object);
            return (uint64_t)(int64_t)NEVA_STATUS_STALE;
        }
        neva_handle_t handle = process_handle_register(
            message->caller, group_object,
            HANDLE_RIGHT_RPC | HANDLE_RIGHT_ADMIN | HANDLE_RIGHT_INSPECT
                | HANDLE_RIGHT_SIGNAL | HANDLE_RIGHT_TRANSFER);
        object_release(group_object);
        return handle ? handle : (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
    }
    if (message->method == JOB_CONTROL_RPC_DUP_MEMBER_GROUP) {
        if (message->arg0 == 0 || message->arg0 > UINT32_MAX
            || message->arg1 == 0 || message->arg2 != 0) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaProcessGroup* selected = NULL;
        uint64_t flags = spinlock_acquire_irqsave(&job->lock);
        if (!job->terminating) {
            for (uint32_t i = 0; i < job->group_count && !selected; i++) {
                NevaProcessGroup* group = job->groups[i];
                if (group->retired || group->session_id != message->arg1) {
                    continue;
                }
                for (uint32_t j = 0; j < group->member_count; j++) {
                    if (group->members[j]->process_id
                            == (uint32_t)message->arg0) {
                        selected = (NevaProcessGroup*)object_acquire(
                            &group->base);
                        break;
                    }
                }
            }
        }
        spinlock_release(&job->lock);
        spinlock_irq_restore(flags);
        if (!selected) return (uint64_t)(int64_t)NEVA_STATUS_NOT_FOUND;
        neva_handle_t handle = process_handle_register(
            message->caller, &selected->base,
            HANDLE_RIGHT_RPC | HANDLE_RIGHT_SIGNAL | HANDLE_RIGHT_INSPECT
                | HANDLE_RIGHT_TRANSFER);
        object_release(&selected->base);
        return handle ? handle : (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
    }
    return (uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED;
}

static uint64_t process_group_rpc(NevaObject* object,
                                  const NevaMessage* message) {
    NevaProcessGroup* group = (NevaProcessGroup*)object;
    if (!message || !message->caller) {
        return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaJobControl* job = group->job_control;
    job_refresh_orphans(job);
    if (message->method == PROCESS_GROUP_RPC_DUP_SESSION_LEADER
        || message->method == PROCESS_GROUP_RPC_DUP_MEMBER_PROCESS) {
        int leader = message->method == PROCESS_GROUP_RPC_DUP_SESSION_LEADER;
        if (message->arg1 || message->arg2 || message->arg0 > UINT32_MAX
            || (leader ? message->arg0 != 0 : message->arg0 == 0)) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaProcessObject* selected = NULL;
        uint64_t flags = spinlock_acquire_irqsave(&job->lock);
        uint32_t pid = leader ? group->session_leader_process_id : (uint32_t)message->arg0;
        for (uint32_t i = 0; !group->retired && i < job->group_count && !selected; i++) {
            NevaProcessGroup* candidate = job->groups[i];
            if (candidate->session_id != group->session_id || (!leader && candidate != group)) continue;
            for (uint32_t j = 0; j < candidate->member_count; j++) {
                if (candidate->members[j]->process_id == pid) {
                    selected = (NevaProcessObject*)object_acquire(&candidate->members[j]->base);
                    break;
                }
            }
        }
        spinlock_release(&job->lock);
        spinlock_irq_restore(flags);
        if (!selected) return (uint64_t)(int64_t)NEVA_STATUS_NOT_FOUND;
        neva_handle_t handle = process_handle_register(message->caller, &selected->base,
            HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_TRANSFER
                | (leader ? HANDLE_RIGHT_SIGNAL : 0));
        object_release(&selected->base);
        return handle ? handle : (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
    }
    if (message->method == PROCESS_GROUP_RPC_DUP_STATE_EVENT) {
        neva_handle_t handle = process_handle_register(
            message->caller, &group->state_event->base, HANDLE_RIGHT_READ);
        return handle != NEVA_INVALID_HANDLE
            ? handle : (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
    }
    if (message->method == PROCESS_GROUP_RPC_QUERY) {
        if (message->arg1 != sizeof(NevaProcessGroupInfoV1)
            || message->arg2 != 0) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaProcessGroupInfoV1 info;
        uint64_t flags = job ? spinlock_acquire_irqsave(&job->lock) : 0;
        info = (NevaProcessGroupInfoV1){
            .magic = NEVA_PROCESS_GROUP_INFO_MAGIC,
            .version = NEVA_JOB_CONTROL_ABI_VERSION,
            .size = sizeof(info),
            .job_control_id = group->job_control_id,
            .session_id = group->session_id,
            .process_group_id = group->process_group_id,
            .generation = group->generation,
            .leader_process_id = group->leader_process_id,
            .leader_process_generation = group->leader_process_generation,
            .member_count = group->member_count,
            .flags = group->flags,
            .state_sequence = group->state_sequence,
        };
        if (job) {
            spinlock_release(&job->lock);
            spinlock_irq_restore(flags);
        }
        return copy_to_rpc(message, (uintptr_t)message->arg0, &info,
                           sizeof(info)) < 0
            ? (uint64_t)(int64_t)NEVA_STATUS_FAULT : NEVA_STATUS_OK;
    }
    if (message->method == PROCESS_GROUP_RPC_VALIDATE_SIGNAL_AUTHORITY) {
        if (message->arg0 == 0 || message->arg0 > UINT32_MAX
            || message->arg1 == 0 || message->arg2 != 0 || !job) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        uint64_t flags = spinlock_acquire_irqsave(&job->lock);
        NevaStatus status = group->retired
                || group->generation != (uint32_t)message->arg0
                || group->session_id != message->arg1
            ? NEVA_STATUS_STALE : NEVA_STATUS_OK;
        spinlock_release(&job->lock);
        spinlock_irq_restore(flags);
        return (uint64_t)(int64_t)status;
    }
    if (message->method == PROCESS_GROUP_RPC_CONTAINS_PROCESS) {
        if (message->arg0 == 0 || message->arg0 > UINT32_MAX
            || message->arg1 == 0 || message->arg1 > UINT32_MAX
            || message->arg2 != 0 || !job) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        uint64_t flags = spinlock_acquire_irqsave(&job->lock);
        NevaStatus status = group->retired
                || group->generation != (uint32_t)message->arg1
            ? NEVA_STATUS_STALE : NEVA_STATUS_NOT_FOUND;
        if (status == NEVA_STATUS_NOT_FOUND) {
            for (uint32_t i = 0; i < group->member_count; i++) {
                if (group->members[i]->process_id == (uint32_t)message->arg0) {
                    status = NEVA_STATUS_OK;
                    break;
                }
            }
        }
        spinlock_release(&job->lock);
        spinlock_irq_restore(flags);
        return (uint64_t)(int64_t)status;
    }
    int conditional_signal = message->method == PROCESS_GROUP_RPC_SIGNAL_IF_MEMBER_UNMASKED;
    int signal_if_member = conditional_signal
        || message->method == PROCESS_GROUP_RPC_SIGNAL_IF_MEMBER;
    if (message->method != PROCESS_GROUP_RPC_SIGNAL && !signal_if_member) {
        return (uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED;
    }
    uint32_t signal_number = signal_if_member
        ? (uint32_t)message->arg1 : (uint32_t)message->arg0;
    uint32_t member_pid = signal_if_member ? (uint32_t)message->arg0 : 0;
    if ((signal_if_member && signal_number == 0) || signal_number >= NEVA_SIGNAL_COUNT
        || (conditional_signal && signal_number == SIGKILL)
        || (signal_if_member && message->arg1 > UINT32_MAX)
        || (signal_if_member && (message->arg0 == 0
                                 || message->arg0 > UINT32_MAX))
        || (!signal_if_member && (message->arg1 == 0
                                  || message->arg1 > UINT32_MAX))
        || message->arg2 != 0 || !job) {
        return (uint64_t)(int64_t)(job ? NEVA_STATUS_INVALID_ARGUMENT
                                      : NEVA_STATUS_STALE);
    }
    uint32_t pids[NEVA_PROCESS_GROUP_MAX_MEMBERS] = { 0 };
    uint32_t generations[NEVA_PROCESS_GROUP_MAX_MEMBERS] = { 0 };
    uint64_t flags = spinlock_acquire_irqsave(&job->lock);
    int member_found = !signal_if_member;
    if (signal_if_member) {
        for (uint32_t i = 0; i < group->member_count; i++) {
            if (group->members[i]->process_id == member_pid) {
                member_found = 1;
                break;
            }
        }
    }
    if (group->retired
        || (!signal_if_member
            && group->generation != (uint32_t)message->arg1)
        || !member_found) {
        spinlock_release(&job->lock);
        spinlock_irq_restore(flags);
        return (uint64_t)(int64_t)(member_found ? NEVA_STATUS_STALE
                                               : NEVA_STATUS_ACCESS_DENIED);
    }
    if (signal_number == 0) {
        NevaStatus status = group->member_count ? NEVA_STATUS_OK : NEVA_STATUS_NOT_FOUND;
        spinlock_release(&job->lock);
        spinlock_irq_restore(flags);
        return (uint64_t)(int64_t)status;
    }
    int orphaned = (group->flags & NEVA_PROCESS_GROUP_FLAG_ORPHANED) != 0;
    uint32_t group_generation = group->generation;
    uint32_t count = group->member_count;
    for (uint32_t i = 0; i < count; i++) {
        pids[i] = group->members[i]->process_id;
        generations[i] = group->members[i]->generation;
    }
    spinlock_release(&job->lock);
    spinlock_irq_restore(flags);

    NevaThread* members[NEVA_PROCESS_GROUP_MAX_MEMBERS] = { 0 };
    NevaStatus status = NEVA_STATUS_OK;
    uint32_t pinned = 0;
    for (; pinned < count; pinned++) {
        members[pinned] = scheduler_find_by_pid(pids[pinned]);
        if (!members[pinned]
            || !service_process_identity_matches(
                   members[pinned], generations[pinned],
                   group->process_group_id, group_generation)) {
            if (members[pinned]) scheduler_thread_release(members[pinned]);
            status = NEVA_STATUS_STALE;
            break;
        }
    }
    if (status == NEVA_STATUS_OK) {
        status = scheduler_signal_process_group(
            members, count, (int)signal_number, conditional_signal ? member_pid : 0,
            conditional_signal && orphaned);
    }
    for (uint32_t i = 0; i < pinned; i++) {
        scheduler_thread_release(members[i]);
    }
    if (status == NEVA_STATUS_OK) (void)event_signal(group->state_event, 1);
    return (uint64_t)(int64_t)status;
}

static uint64_t factory_rpc(NevaObject* object, const NevaMessage* message) {
    NevaProcessFactory* factory = (NevaProcessFactory*)object;
    if (!message || !message->caller) return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
    if (message->method == PROCESS_FACTORY_RPC_CREATE_JOB_CONTROL) {
        if (factory != &g_root_factory) {
            return (uint64_t)(int64_t)NEVA_STATUS_ACCESS_DENIED;
        }
        return factory_create_job_control(message);
    }
    if (message->method == PROCESS_FACTORY_RPC_DERIVE_USER) {
        if (factory != &g_root_factory
            || !service_runtime_is_bootstrap_init(message->caller)
            || message->arg1 != sizeof(NevaUserFactoryCreateV1)) {
            return (uint64_t)(int64_t)NEVA_STATUS_ACCESS_DENIED;
        }
        NevaUserFactoryCreateV1 create;
        if (copy_from_rpc(message, &create, (uintptr_t)message->arg0,
                          sizeof(create)) < 0) {
            return (uint64_t)(int64_t)NEVA_STATUS_FAULT;
        }
        if (create.magic != NEVA_USER_FACTORY_MAGIC
            || create.version != NEVA_SERVICE_ABI_VERSION
            || create.size != sizeof(create) || create.flags != 0
            || create.reserved != 0 || create.max_domains == 0
            || create.max_domains > 4 || create.max_ports > 4
            || !domain_limits_valid(&create.domain_ceiling,
                                    &g_root_factory.ceiling)
            || create.domain_ceiling.flags != 0) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaProcessFactory* derived =
            (NevaProcessFactory*)kmalloc(sizeof(*derived));
        if (!derived) return (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
        object_init_typed(&derived->base, &factory_vtable,
                          NEVA_OBJECT_PROCESS_FACTORY);
        derived->ceiling = create.domain_ceiling;
        derived->factory_id = next_nonzero(&g_next_factory_id);
        derived->max_domains = create.max_domains;
        derived->max_ports = create.max_ports;
        derived->user_scoped = 1;
        neva_handle_t handle = process_handle_register(
            message->caller, &derived->base,
            HANDLE_RIGHT_RPC | HANDLE_RIGHT_ADMIN | HANDLE_RIGHT_TRANSFER);
        if (handle == NEVA_INVALID_HANDLE) {
            derived->base.vtable->destroy(&derived->base);
            return (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
        }
        return handle;
    }
    NevaStatus authorization = factory_authorize_user(
        factory, message->caller, 0);
    if (authorization != NEVA_STATUS_OK) {
        return (uint64_t)(int64_t)authorization;
    }
    if (message->method == PROCESS_FACTORY_RPC_CREATE_DOMAIN) {
        if (message->arg1 != sizeof(NevaDomainLimitsV1)) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaDomainLimitsV1 limits;
        if (copy_from_rpc(message, &limits, (uintptr_t)message->arg0,
                          sizeof(limits)) < 0) {
            return (uint64_t)(int64_t)NEVA_STATUS_FAULT;
        }
        if (!domain_limits_valid(&limits, &factory->ceiling)) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        authorization = factory_authorize_user(factory, message->caller, 1);
        if (authorization != NEVA_STATUS_OK) {
            return (uint64_t)(int64_t)authorization;
        }
        NevaServiceDomain* domain = domain_create(factory, &limits);
        if (!domain) return (uint64_t)(int64_t)NEVA_STATUS_LIMIT_REACHED;
        neva_handle_t handle = process_handle_register(
            message->caller, &domain->base,
            HANDLE_RIGHT_RPC | HANDLE_RIGHT_SIGNAL | HANDLE_RIGHT_INSPECT
                | HANDLE_RIGHT_ADMIN
                | (factory->user_scoped ? 0 : HANDLE_RIGHT_TRANSFER));
        if (handle == NEVA_INVALID_HANDLE) {
            domain_destroy(&domain->base);
            return (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
        }
        return handle;
    }
    if (message->method == PROCESS_FACTORY_RPC_SPAWN) {
        return (uint64_t)(int64_t)factory_spawn(factory, message);
    }
    if (message->method == PROCESS_FACTORY_RPC_CREATE_SERVICE_PORT) {
        if (message->arg1 != sizeof(NevaServicePortCreateV1)) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaServicePortCreateV1 create;
        if (copy_from_rpc(message, &create, (uintptr_t)message->arg0,
                          sizeof(create)) < 0) {
            return (uint64_t)(int64_t)NEVA_STATUS_FAULT;
        }
        if (create.magic != NEVA_SERVICE_PORT_MAGIC
            || create.version != NEVA_SERVICE_ABI_VERSION
            || create.size != sizeof(create)
            || (create.flags & ~NEVA_SERVICE_PORT_FLAGS_MASK) != 0
            || create.queue_limit == 0
            || create.queue_limit > NEVA_SERVICE_QUEUE_MAX
            || create.inflight_limit == 0
            || create.inflight_limit > NEVA_SERVICE_INFLIGHT_MAX
            || create.reserved != 0 || create.interface_id == 0) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        if (factory->user_scoped
            && (create.flags != 0
                || create.interface_id
                       != NEVA_USER_CATALOG_INTERFACE_BASE
                              + message->caller->euid)) {
            return (uint64_t)(int64_t)NEVA_STATUS_ACCESS_DENIED;
        }
        NevaEvent* activation = NULL;
        if (create.activation_event_handle != NEVA_INVALID_HANDLE) {
            NevaObject* event = process_handle_acquire_typed(
                message->caller, create.activation_event_handle,
                HANDLE_RIGHT_WRITE, NEVA_OBJECT_EVENT, NULL);
            if (!event) return (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
            activation = (NevaEvent*)event;
        }
        if ((create.flags & NEVA_SERVICE_PORT_FLAG_ACTIVATABLE) != 0
            && !activation) {
            object_release(activation ? &activation->base : NULL);
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        authorization = factory_authorize_user(factory, message->caller, 1);
        if (authorization != NEVA_STATUS_OK) {
            object_release(activation ? &activation->base : NULL);
            return (uint64_t)(int64_t)authorization;
        }
        uint64_t factory_flags = spinlock_acquire_irqsave(&factory->lock);
        if (factory->port_count >= factory->max_ports) {
            spinlock_release(&factory->lock);
            spinlock_irq_restore(factory_flags);
            object_release(activation ? &activation->base : NULL);
            return (uint64_t)(int64_t)NEVA_STATUS_LIMIT_REACHED;
        }
        factory->port_count++;
        spinlock_release(&factory->lock);
        spinlock_irq_restore(factory_flags);

        NevaServicePort* port = (NevaServicePort*)kmalloc(sizeof(*port));
        if (!port) {
            factory_flags = spinlock_acquire_irqsave(&factory->lock);
            factory->port_count--;
            spinlock_release(&factory->lock);
            spinlock_irq_restore(factory_flags);
            object_release(activation ? &activation->base : NULL);
            return (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
        }
        object_init_typed(&port->base, &port_vtable, NEVA_OBJECT_SERVICE_PORT);
        port->activation_event = activation;
        port->factory = (NevaProcessFactory*)object_acquire(&factory->base);
        port->interface_id = create.interface_id;
        port->generation = 1;
        port->next_invocation = 1;
        port->next_queue_sequence = 1;
        port->flags = create.flags;
        port->queue_limit = create.queue_limit;
        port->inflight_limit = create.inflight_limit;
        port->calls = (ServiceCall*)kmalloc(
            (size_t)create.inflight_limit * sizeof(*port->calls));
        if (!port->calls) {
            if (activation) object_release(&activation->base);
            object_release(&factory->base);
            kfree(port);
            factory_flags = spinlock_acquire_irqsave(&factory->lock);
            factory->port_count--;
            spinlock_release(&factory->lock);
            spinlock_irq_restore(factory_flags);
            return (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
        }

        uint64_t registry_flags = spinlock_acquire_irqsave(&g_port_registry_lock);
        int registry_slot = -1;
        for (uint32_t i = 0; i < 64; i++) {
            if (!g_ports[i]) {
                g_ports[i] = port;
                registry_slot = (int)i;
                break;
            }
        }
        spinlock_release(&g_port_registry_lock);
        spinlock_irq_restore(registry_flags);
        if (registry_slot < 0) {
            if (activation) object_release(&activation->base);
            kfree(port->calls);
            object_release(&factory->base);
            kfree(port);
            factory_flags = spinlock_acquire_irqsave(&factory->lock);
            factory->port_count--;
            spinlock_release(&factory->lock);
            spinlock_irq_restore(factory_flags);
            return (uint64_t)(int64_t)NEVA_STATUS_LIMIT_REACHED;
        }
        neva_handle_t handle = process_handle_register(
            message->caller, &port->base,
            HANDLE_RIGHT_RPC | HANDLE_RIGHT_ADMIN | HANDLE_RIGHT_INSPECT
                | (factory->user_scoped ? 0 : HANDLE_RIGHT_TRANSFER));
        if (handle == NEVA_INVALID_HANDLE) {
            port_destroy(&port->base);
            return (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
        }
        return handle;
    }
    return (uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED;
}

static uint64_t process_rpc(NevaObject* object, const NevaMessage* message) {
    NevaProcessObject* process = (NevaProcessObject*)object;
    if (!message || !message->caller) return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
    if (message->method == PROCESS_RPC_SETSID || message->method == PROCESS_RPC_SETPGID) {
        return process_change_group(process, message, message->method == PROCESS_RPC_SETSID);
    }
    if (message->method == PROCESS_RPC_GETSID || message->method == PROCESS_RPC_GETPGID
        || message->method == PROCESS_RPC_DUP_GROUP) {
        if (message->arg0 > UINT32_MAX || message->arg1 || message->arg2) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        if (message->arg0 && message->caller->id != process->process_id) {
            return (uint64_t)(int64_t)NEVA_STATUS_ACCESS_DENIED;
        }
        if (message->arg0 && message->method != PROCESS_RPC_DUP_GROUP) {
            // Discovery is authorized by the caller's own Process capability
            // and the same credential policy as System process inspection.
            NevaThread* target = scheduler_find_by_pid((uint32_t)message->arg0);
            if (!target) return (uint64_t)(int64_t)NEVA_STATUS_NOT_FOUND;
            uint64_t result = (uint64_t)(int64_t)NEVA_STATUS_ACCESS_DENIED;
            if (process_may_inspect(message->caller, target)) {
                NevaProcessGroup* peer = target->service_process
                    ? process_group_pin(target->service_process) : NULL;
                result = peer ? message->method == PROCESS_RPC_GETSID
                    ? peer->session_leader_process_id : peer->leader_process_id
                    : (uint64_t)(int64_t)NEVA_STATUS_NOT_FOUND;
                if (peer) object_release(&peer->base);
            }
            scheduler_thread_release(target);
            return result;
        }
        NevaProcessGroup* group = process_group_pin(process);
        if (group && message->arg0) {
            NevaProcessGroup* selected = NULL;
            NevaJobControl* job = group->job_control;
            uint64_t flags = spinlock_acquire_irqsave(&job->lock);
            for (uint32_t i = 0; i < job->group_count; i++) {
                NevaProcessGroup* candidate = job->groups[i];
                if (!candidate->retired && candidate->session_id == group->session_id
                    && candidate->leader_process_id == message->arg0) {
                    selected = (NevaProcessGroup*)object_acquire(&candidate->base);
                    break;
                }
            }
            spinlock_release(&job->lock);
            spinlock_irq_restore(flags);
            object_release(&group->base);
            group = selected;
        }
        if (!group) return (uint64_t)(int64_t)NEVA_STATUS_NOT_FOUND;
        uint64_t result = message->method == PROCESS_RPC_GETSID
            ? group->session_leader_process_id : group->leader_process_id;
        if (message->method == PROCESS_RPC_DUP_GROUP) {
            // ADMIN over one's own or a direct child's Process scopes group
            // discovery; an inspect-only Process is never a signal delegation.
            result = (message->caller->id == process->process_id
                || message->caller->id == process->parent_process_id)
                ? process_handle_register(message->caller, &group->base,
                    HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_SIGNAL | HANDLE_RIGHT_TRANSFER)
                : (uint64_t)(int64_t)NEVA_STATUS_ACCESS_DENIED;
            if (!result) result = (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
        }
        object_release(&group->base);
        return result;
    }
    if (message->method == PROCESS_RPC_QUERY) {
        NevaProcessInfoV1 info;
        uint64_t flags = spinlock_acquire_irqsave(&process->lock);
        info = (NevaProcessInfoV1){
            .magic = NEVA_PROCESS_INFO_MAGIC,
            .version = NEVA_SERVICE_ABI_VERSION,
            .size = sizeof(info),
            .process_id = process->process_id,
            .parent_process_id = process->parent_process_id,
            .domain_id = process->domain->domain_id,
            .state = process->state,
            .generation = process->generation,
            .exit_status = process->exit_status,
            .uid = process->uid,
            .gid = process->gid,
            .euid = process->euid,
            .egid = process->egid,
        };
        spinlock_release(&process->lock);
        spinlock_irq_restore(flags);
        return copy_to_rpc(message, (uintptr_t)message->arg0, &info,
                           sizeof(info)) < 0
            ? (uint64_t)(int64_t)NEVA_STATUS_FAULT : NEVA_STATUS_OK;
    }
    if (message->method == PROCESS_RPC_QUERY_JOB_CONTROL) {
        if (message->arg1 != sizeof(NevaProcessJobInfoV1)
            || message->arg2 != 0) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaProcessJobInfoV1 info;
        uint64_t flags = spinlock_acquire_irqsave(&process->lock);
        info = (NevaProcessJobInfoV1){
            .magic = NEVA_PROCESS_JOB_INFO_MAGIC,
            .version = NEVA_JOB_CONTROL_ABI_VERSION,
            .size = sizeof(info),
            .process_id = process->process_id,
            .process_generation = process->generation,
            .state = process->state,
            .last_transition = process->last_transition,
            .state_sequence = process->state_sequence,
            .job_control_id = process->job_control_id,
            .session_id = process->session_id,
            .process_group_id = process->process_group_id,
            .process_group_generation = process->process_group_generation,
            .flags = process->job_flags,
        };
        spinlock_release(&process->lock);
        spinlock_irq_restore(flags);
        return copy_to_rpc(message, (uintptr_t)message->arg0, &info,
                           sizeof(info)) < 0
            ? (uint64_t)(int64_t)NEVA_STATUS_FAULT : NEVA_STATUS_OK;
    }
    if (message->method == PROCESS_RPC_SIGNAL) {
        if (message->arg0 >= NEVA_SIGNAL_COUNT || message->arg1 || message->arg2) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        // A retained Process capability is the identity and signal authority,
        // including the exited child whose wait status has not been consumed.
        if (message->arg0 == 0) return NEVA_STATUS_OK;
        NevaThread* target = scheduler_find_by_pid(process->process_id);
        if (!target) return (uint64_t)(int64_t)NEVA_STATUS_BAD_STATE;
        int result = scheduler_signal_thread(target, (int)message->arg0);
        scheduler_thread_release(target);
        return result == 0 ? NEVA_STATUS_OK
            : (uint64_t)(int64_t)(result <= NEVA_STATUS_INVALID_ARGUMENT
                                  && result >= NEVA_STATUS_LIMIT_REACHED
                                      ? result : NEVA_STATUS_BAD_STATE);
    }
    if (message->method == PROCESS_RPC_TERMINATE) {
        return scheduler_request_kill(process->process_id,
                                      (int)message->arg0) == 0
            ? NEVA_STATUS_OK : (uint64_t)(int64_t)NEVA_STATUS_BAD_STATE;
    }
    if (message->method == PROCESS_RPC_DUP_EXIT_EVENT) {
        NevaEvent* event = event_create(0, 1);
        if (!event) return (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
        object_acquire(&event->base); // Process waiter ownership.
        uint64_t flags = spinlock_acquire_irqsave(&process->lock);
        int terminal = process->state == NEVA_PROCESS_EXITED;
        int admitted = terminal
            || process->exit_waiter_count < PROCESS_EXIT_WAITER_MAX;
        if (admitted && !terminal) {
            process->exit_waiters[process->exit_waiter_count++] = event;
        }
        spinlock_release(&process->lock);
        spinlock_irq_restore(flags);
        if (!admitted) {
            object_release(&event->base);
            return (uint64_t)(int64_t)NEVA_STATUS_LIMIT_REACHED;
        }
        neva_handle_t handle = process_handle_register(
            message->caller, &event->base, HANDLE_RIGHT_READ);
        if (handle == NEVA_INVALID_HANDLE) {
            if (!terminal) {
                flags = spinlock_acquire_irqsave(&process->lock);
                for (uint32_t i = 0; i < process->exit_waiter_count; i++) {
                    if (process->exit_waiters[i] != event) continue;
                    process->exit_waiters[i] = process->exit_waiters[
                        --process->exit_waiter_count];
                    break;
                }
                spinlock_release(&process->lock);
                spinlock_irq_restore(flags);
            }
            object_release(&event->base);
            return (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
        }
        if (terminal) (void)event_signal(event, 1);
        if (terminal) object_release(&event->base);
        return handle;
    }
    if (message->method == PROCESS_RPC_DUP_STATE_EVENT) {
        neva_handle_t handle = process_handle_register(
            message->caller, &process->state_event->base, HANDLE_RIGHT_READ);
        return handle != NEVA_INVALID_HANDLE
            ? handle : (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
    }
    if (message->method == PROCESS_RPC_RESUME) {
        uint64_t flags = spinlock_acquire_irqsave(&process->lock);
        int allowed = process->state == NEVA_PROCESS_SUSPENDED
            && !process->resume_consumed;
        if (allowed) process->resume_consumed = 1;
        spinlock_release(&process->lock);
        spinlock_irq_restore(flags);
        if (!allowed) return (uint64_t)(int64_t)NEVA_STATUS_BAD_STATE;
        if (scheduler_resume_thread(process->process_id) < 0) {
            return (uint64_t)(int64_t)NEVA_STATUS_BAD_STATE;
        }
        flags = spinlock_acquire_irqsave(&process->lock);
        process->state = NEVA_PROCESS_RUNNING;
        process->last_transition = NEVA_PROCESS_TRANSITION_RUNNING;
        process->state_sequence++;
        if (process->state_sequence == 0) process->state_sequence = 1;
        spinlock_release(&process->lock);
        spinlock_irq_restore(flags);
        (void)event_signal(process->state_event, 1);
        return NEVA_STATUS_OK;
    }
    return (uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED;
}

static uint64_t domain_rpc(NevaObject* object, const NevaMessage* message) {
    NevaServiceDomain* domain = (NevaServiceDomain*)object;
    if (!message || !message->caller) return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
    if (message->method == SERVICE_DOMAIN_RPC_QUERY) {
        NevaDomainInfoV1 info;
        uint64_t flags = spinlock_acquire_irqsave(&domain->lock);
        info = (NevaDomainInfoV1){
            .magic = NEVA_DOMAIN_INFO_MAGIC,
            .version = NEVA_SERVICE_ABI_VERSION,
            .size = sizeof(info),
            .domain_id = domain->domain_id,
            .flags = domain->limits.flags,
            .generation = domain->generation,
            .state = domain->state,
            .process_count = domain->process_count,
            .max_processes = domain->limits.max_processes,
            .reserved_pages = domain->quota.reserved_pages,
            .committed_private_pages = domain->quota.committed_private_pages,
            .resident_pages = domain->quota.resident_pages,
            .pinned_pages = domain->quota.pinned_pages,
        };
        spinlock_release(&domain->lock);
        spinlock_irq_restore(flags);
        return copy_to_rpc(message, (uintptr_t)message->arg0, &info,
                           sizeof(info)) < 0
            ? (uint64_t)(int64_t)NEVA_STATUS_FAULT : NEVA_STATUS_OK;
    }
    if (message->method == SERVICE_DOMAIN_RPC_DUP_EMPTY_EVENT) {
        neva_handle_t handle = process_handle_register(
            message->caller, &domain->empty_event->base, HANDLE_RIGHT_READ);
        return handle != NEVA_INVALID_HANDLE
            ? handle : (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
    }
    if (message->method == SERVICE_DOMAIN_RPC_TERMINATE) {
        uint32_t pids[NEVA_DOMAIN_MAX_PROCESSES] = { 0 };
        uint64_t flags = spinlock_acquire_irqsave(&domain->lock);
        if (domain->state == NEVA_DOMAIN_EMPTY) {
            spinlock_release(&domain->lock);
            spinlock_irq_restore(flags);
            return NEVA_STATUS_OK;
        }
        int already_empty = domain->process_count == 0;
        domain->state = already_empty ? NEVA_DOMAIN_EMPTY
                                      : NEVA_DOMAIN_TERMINATING;
        for (uint32_t i = 0; i < domain->limits.max_processes; i++) {
            pids[i] = domain->member_pids[i];
        }
        spinlock_release(&domain->lock);
        spinlock_irq_restore(flags);
        if (already_empty) (void)event_signal(domain->empty_event, 1);
        for (uint32_t i = 0; i < domain->limits.max_processes; i++) {
            if (pids[i]) (void)scheduler_request_kill(pids[i], (int)message->arg0);
        }
        return NEVA_STATUS_OK;
    }
    return (uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED;
}

void service_runtime_init(void) {
    if (g_runtime_ready) return;
    object_init_typed(&g_root_factory.base, &factory_vtable,
                      NEVA_OBJECT_PROCESS_FACTORY);
    g_root_factory.ceiling = (NevaDomainLimitsV1){
        .magic = NEVA_DOMAIN_LIMITS_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(NevaDomainLimitsV1),
        .flags = NEVA_DOMAIN_FLAGS_MASK,
        .max_processes = NEVA_DOMAIN_MAX_PROCESSES,
        .max_handles = NEVA_DOMAIN_MAX_HANDLES,
        .max_reserved_pages = VM_LIMIT_RESERVED_PAGES,
        .max_committed_private_pages = VM_LIMIT_COMMITTED_PRIVATE_PAGES,
        .max_resident_pages = VM_LIMIT_RESIDENT_PAGES,
        .max_shared_mapped_pages = VM_LIMIT_SHARED_MAPPED_PAGES,
        .max_pinned_pages = VM_LIMIT_PINNED_PAGES,
    };
    g_root_factory.factory_id = next_nonzero(&g_next_factory_id);
    g_root_factory.max_domains = NEVA_DOMAIN_MAX_PROCESSES;
    g_root_factory.max_ports = 64;
    object_acquire(&g_root_factory.base);
    g_runtime_ready = 1;
}

void service_runtime_set_init_recovery(void (*handler)(void)) {
    g_init_recovery_handler = handler;
}

int service_runtime_is_bootstrap_init(const NevaThread* thread) {
    return thread && thread->service_process == g_bootstrap_init_process;
}

int service_process_identity_matches(const NevaThread* thread,
                                     uint32_t process_generation,
                                     uint64_t process_group_id,
                                     uint32_t process_group_generation) {
    if (!thread || !thread->service_process) return 0;
    NevaProcessObject* process = thread->service_process;
    uint64_t flags = spinlock_acquire_irqsave(&process->lock);
    int matches = process->generation == process_generation
        && process->process_group_id == process_group_id
        && process->process_group_generation == process_group_generation
        && process_state_live(process->state);
    spinlock_release(&process->lock);
    spinlock_irq_restore(flags);
    return matches;
}

int service_process_wait_matches(const NevaThread* thread,
                                 uint32_t selector_type,
                                 uint64_t selector_id,
                                 uint32_t selector_generation) {
    if (!thread) return 0;
    if (!thread->service_process) {
        return selector_type == NEVA_OBJECT_PROCESS
            ? thread->service_process_id == selector_id
                  && thread->service_process_generation == selector_generation
            : selector_type == NEVA_OBJECT_PROCESS_GROUP
                  && thread->service_process_group_id == selector_id
                  && thread->service_process_group_generation
                         == selector_generation;
    }
    NevaProcessObject* process = thread->service_process;
    uint64_t flags = spinlock_acquire_irqsave(&process->lock);
    int matches = selector_type == NEVA_OBJECT_PROCESS
        ? process->process_id == selector_id
              && process->generation == selector_generation
        : selector_type == NEVA_OBJECT_PROCESS_GROUP
              && process->process_group_id == selector_id
              && process->process_group_generation == selector_generation;
    spinlock_release(&process->lock);
    spinlock_irq_restore(flags);
    return matches;
}

uint32_t service_process_generation(const NevaThread* thread) {
    if (!thread || !thread->service_process) return 0;
    NevaProcessObject* process = thread->service_process;
    uint64_t flags = spinlock_acquire_irqsave(&process->lock);
    uint32_t generation = process->generation;
    spinlock_release(&process->lock);
    spinlock_irq_restore(flags);
    return generation;
}

NevaStatus service_wait_selector_identity(NevaObject* selector,
                                          uint32_t* type_out,
                                          uint64_t* id_out,
                                          uint32_t* generation_out) {
    if (!selector || !type_out || !id_out || !generation_out) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (selector->type == NEVA_OBJECT_PROCESS) {
        NevaProcessObject* process = (NevaProcessObject*)selector;
        uint64_t flags = spinlock_acquire_irqsave(&process->lock);
        *type_out = NEVA_OBJECT_PROCESS;
        *id_out = process->process_id;
        *generation_out = process->generation;
        spinlock_release(&process->lock);
        spinlock_irq_restore(flags);
        return NEVA_STATUS_OK;
    }
    if (selector->type == NEVA_OBJECT_PROCESS_GROUP) {
        NevaProcessGroup* group = (NevaProcessGroup*)selector;
        NevaJobControl* job = group->job_control;
        uint64_t flags = job ? spinlock_acquire_irqsave(&job->lock) : 0;
        // A retained group capability remains a valid selector for reports
        // queued before the last member detached. Retirement forbids mutation
        // and signalling, but must not make an exact child report uncollectable.
        *type_out = NEVA_OBJECT_PROCESS_GROUP;
        *id_out = group->process_group_id;
        *generation_out = group->generation;
        if (job) {
            spinlock_release(&job->lock);
            spinlock_irq_restore(flags);
        }
        return NEVA_STATUS_OK;
    }
    return NEVA_STATUS_BAD_HANDLE;
}

uint64_t service_process_record_transition(NevaThread* thread,
                                           uint32_t state,
                                           uint32_t transition) {
    if (!thread || !thread->service_process) return 0;
    NevaProcessObject* process = thread->service_process;
    uint64_t flags = spinlock_acquire_irqsave(&process->lock);
    process->state = state;
    process->last_transition = transition;
    process->state_sequence++;
    if (process->state_sequence == 0) process->state_sequence = 1;
    uint64_t sequence = process->state_sequence;
    spinlock_release(&process->lock);
    spinlock_irq_restore(flags);
    return sequence;
}

void service_process_signal_state(NevaThread* thread) {
    if (!thread || !thread->service_process) return;
    (void)event_signal(thread->service_process->state_event, 1);
}

NevaStatus service_bootstrap_catalog_publish(NevaThread* thread,
                                             NevaObject* object,
                                             uint32_t rights) {
    const uint32_t ceiling = HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC;
    if (!service_runtime_is_bootstrap_init(thread) || !object
        || object->type != NEVA_OBJECT_REMOTE_OBJECT || rights == 0
        || (rights & ~ceiling) != 0) {
        return NEVA_STATUS_ACCESS_DENIED;
    }

    object_acquire(object);
    uint64_t flags = spinlock_acquire_irqsave(&g_bootstrap_catalog_lock);
    if (g_bootstrap_catalog) {
        spinlock_release(&g_bootstrap_catalog_lock);
        spinlock_irq_restore(flags);
        object_release(object);
        return NEVA_STATUS_ALREADY_EXISTS;
    }
    g_bootstrap_catalog = object;
    g_bootstrap_catalog_rights = rights;
    g_bootstrap_catalog_owner = thread->id;
    spinlock_release(&g_bootstrap_catalog_lock);
    spinlock_irq_restore(flags);
    return NEVA_STATUS_OK;
}

NevaObject* service_bootstrap_catalog_lookup(uint32_t* rights) {
    uint64_t flags = spinlock_acquire_irqsave(&g_bootstrap_catalog_lock);
    NevaObject* object = g_bootstrap_catalog
        ? object_acquire(g_bootstrap_catalog) : NULL;
    if (object && rights) *rights = g_bootstrap_catalog_rights;
    spinlock_release(&g_bootstrap_catalog_lock);
    spinlock_irq_restore(flags);
    return object;
}

void service_bootstrap_catalog_release_owner(uint32_t process_id) {
    if (process_id == 0) return;
    NevaObject* object = NULL;
    uint64_t flags = spinlock_acquire_irqsave(&g_bootstrap_catalog_lock);
    if (g_bootstrap_catalog_owner == process_id) {
        object = g_bootstrap_catalog;
        g_bootstrap_catalog = NULL;
        g_bootstrap_catalog_rights = 0;
        g_bootstrap_catalog_owner = 0;
    }
    spinlock_release(&g_bootstrap_catalog_lock);
    spinlock_irq_restore(flags);
    if (object) object_release(object);
}

int service_bootstrap_init_process(NevaThread* thread,
                                   NevaObject* boot_bundle) {
    if (!thread || !thread->address_space || !thread->handles || !g_runtime_ready
        || !boot_bundle || boot_bundle->type != NEVA_OBJECT_BOOT_BUNDLE) {
        return -1;
    }
    NevaDomainLimitsV1 limits = g_root_factory.ceiling;
    limits.flags = NEVA_DOMAIN_FLAG_CRITICAL;
    NevaServiceDomain* domain = domain_create(&g_root_factory, &limits);
    if (!domain) return -1;
    NevaProcessObject* process = process_object_create(
        thread, domain, NEVA_PROCESS_RUNNING);
    if (!process) return -1;

    NevaObject* console = handle_acquire(1);
    NevaObject* system = handle_acquire(2);
    if (!console || !system) {
        object_release(console);
        object_release(system);
        return -1;
    }
    NevaObject* objects[8] = {
        console, system, &process->base, &domain->base,
        &g_root_factory.base, boot_bundle, credential_authority(),
        device_resource_catalog(),
    };
    uint32_t rights[8] = {
        HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC
            | HANDLE_RIGHT_ADMIN | HANDLE_RIGHT_TRANSFER,
        HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC | HANDLE_RIGHT_TRANSFER,
        HANDLE_RIGHT_RPC | HANDLE_RIGHT_SIGNAL | HANDLE_RIGHT_INSPECT
            | HANDLE_RIGHT_ADMIN,
        HANDLE_RIGHT_RPC | HANDLE_RIGHT_SIGNAL | HANDLE_RIGHT_INSPECT
            | HANDLE_RIGHT_ADMIN,
        HANDLE_RIGHT_RPC | HANDLE_RIGHT_ADMIN,
        HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC | HANDLE_RIGHT_EXECUTE
            | HANDLE_RIGHT_ENUMERATE | HANDLE_RIGHT_INSPECT
            | HANDLE_RIGHT_TRANSFER,
        HANDLE_RIGHT_WRITE | HANDLE_RIGHT_TRANSFER,
        HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_ENUMERATE
            | HANDLE_RIGHT_ADMIN | HANDLE_RIGHT_TRANSFER,
    };
    const char* names[8] = {
        "console", "system", "process", "domain", "factory",
        "bundle", "credential", "devices",
    };
    uint16_t name_lengths[8] = { 7, 6, 7, 6, 7, 6, 10, 7 };
    uint32_t handle_count = 8;
    neva_handle_t handles[8] = { 0 };
    for (uint32_t i = 0; i < handle_count; i++) {
        handles[i] = process_handle_register(thread, objects[i], rights[i]);
        if (handles[i] == NEVA_INVALID_HANDLE) {
            object_release(console);
            object_release(system);
            return -1;
        }
    }
    object_release(console);
    object_release(system);

    uintptr_t physical = pmm_alloc_committed_page();
    if (!physical) return -1;
    uint8_t* page = physical_to_kernel(physical);
    for (size_t i = 0; i < MMU_PAGE_SIZE; i++) page[i] = 0;
    uint32_t handles_offset = sizeof(NevaStartupInfoV1);
    uint32_t strings_offset = handles_offset
        + handle_count * sizeof(NevaStartupHandleV1);
    uint16_t string_bytes = 0;
    for (uint32_t i = 0; i < handle_count; i++) {
        string_bytes += name_lengths[i];
    }
    NevaStartupInfoV1* info = (NevaStartupInfoV1*)page;
    *info = (NevaStartupInfoV1){
        .magic = NEVA_STARTUP_INFO_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .header_size = sizeof(*info),
        .total_size = strings_offset + string_bytes,
        .generation = 1,
        .process_id = thread->id,
        .domain_id = domain->domain_id,
        .handles_offset = handles_offset,
        .strings_offset = strings_offset,
        .handle_count = (uint16_t)handle_count,
        .string_bytes = string_bytes,
        .flags = NEVA_STARTUP_FLAG_BOOTSTRAP,
        .boot_nonce = prng_next(),
#ifdef NEVA_B2_INIT_DEATH_TEST
        .unit_id = 0xB2DEADU,
#else
        .unit_id = 1,
#endif
        .instance_generation = 1,
    };
    NevaStartupHandleV1* records = (NevaStartupHandleV1*)(page + handles_offset);
    uint8_t* strings = page + strings_offset;
    uint16_t cursor = 0;
    for (uint32_t i = 0; i < handle_count; i++) {
        records[i] = (NevaStartupHandleV1){
            .handle = handles[i],
            .rights = rights[i],
            .name_offset = cursor,
            .name_length = name_lengths[i],
            .object_type = objects[i]->type,
        };
        for (uint16_t j = 0; j < name_lengths[i]; j++) {
            strings[cursor++] = (uint8_t)names[i][j];
        }
    }
    VmAreaSpec spec = {
        .start = USER_STARTUP_INFO_BASE,
        .end = USER_STARTUP_INFO_BASE + USER_PAGE_SIZE,
        .prot = VM_PROT_READ,
        .max_prot = VM_PROT_READ,
        .map_flags = VM_MAP_PRIVATE | VM_MAP_DONTFORK,
        .attributes = VM_AREA_RESERVED,
        .kind = VM_AREA_ANONYMOUS,
        .owner_id = VM_OWNER_STARTUP_INFO,
    };
    uint64_t irq_state = vm_address_lock(&thread->address_space->vm);
    NevaStatus status = vm_area_insert(&thread->address_space->vm.areas, &spec);
    if (status == NEVA_STATUS_OK
        && mmu_map_page(thread->address_space, USER_STARTUP_INFO_BASE, physical,
                        PTE_USER_PRIVATE_RO) < 0) {
        status = NEVA_STATUS_NO_MEMORY;
    }
    vm_address_unlock(&thread->address_space->vm, irq_state);
    if (status != NEVA_STATUS_OK) {
        pmm_free_page(physical);
        return -1;
    }
    VmQuota quota;
    vm_quota_snapshot(&thread->address_space->vm, &quota);
    if (domain_reserve_process(domain, &quota, handle_count)
            != NEVA_STATUS_OK) {
        return -1;
    }
    vm_quota_set_parent(&thread->address_space->vm, domain,
                        domain_quota_charge, domain_quota_release);
    process->reserved_quota = (VmQuota){ 0 };
    process->reserved_handles = handle_count;
    object_acquire(&process->base);
    thread->service_process = process;
    thread->service_domain = domain;
    thread->intrinsic_process_handle = handles[2];
    if (domain_publish_member(domain, thread->id) < 0) return -1;
    g_bootstrap_init_process = process;
    return 0;
}

void service_process_exec_committed(NevaThread* thread) {
    if (!thread || !thread->service_process) return;
    NevaProcessObject* process = thread->service_process;
    uint64_t flags = spinlock_acquire_irqsave(&process->lock);
    process->exec_committed = 1;
    spinlock_release(&process->lock);
    spinlock_irq_restore(flags);
}

void service_process_stopped(NevaThread* thread, int exit_status) {
    if (!thread || !thread->service_process) return;
    device_resource_domain_stopped((NevaObject*)thread->service_domain);
    NevaProcessObject* process = thread->service_process;
    uint64_t flags = spinlock_acquire_irqsave(&process->lock);
    if (process->state != NEVA_PROCESS_EXITED) {
        process->state = NEVA_PROCESS_EXITED;
        if (process->job_group) __atomic_store_n(&process->job_group->job_control->orphan_dirty,
                                                1, __ATOMIC_RELEASE);
        process->last_transition = NEVA_PROCESS_TRANSITION_EXITED;
        process->state_sequence++;
        if (process->state_sequence == 0) process->state_sequence = 1;
        process->exit_status = exit_status;
        process->thread = NULL;
    }
    spinlock_release(&process->lock);
    spinlock_irq_restore(flags);
}

static void job_control_detach_exit(NevaProcessObject* process) {
    if (!process) return;
    NevaProcessGroup* group = process_group_pin(process);
    if (!group) return;
    NevaJobControl* job = group->job_control;
    uint64_t process_flags;
    int detached = 0;

    NevaProcessGroup* release_registry = NULL;
    uint64_t flags = spinlock_acquire_irqsave(&job->lock);
    process_flags = spinlock_acquire_irqsave(&process->lock);
    if (process->job_group == group) {
        uint32_t index = group->member_count;
        for (uint32_t i = 0; i < group->member_count; i++) {
            if (group->members[i] == process) { index = i; break; }
        }
        if (index < group->member_count) {
            for (uint32_t i = index + 1U; i < group->member_count; i++) {
                group->members[i - 1U] = group->members[i];
            }
            group->members[--group->member_count] = NULL;
            if (job->member_count > 0) job->member_count--;
            group->state_sequence++;
            if (group->state_sequence == 0) group->state_sequence = 1;
            process->job_group = NULL;
            detached = 1;
            if (group->member_count == 0) {
                group_remove_from_job_locked(job, group);
                release_registry = group;
            }
        }
    }
    spinlock_release(&process->lock);
    spinlock_irq_restore(process_flags);
    spinlock_release(&job->lock);
    spinlock_irq_restore(flags);
    job_refresh_orphans(job);
    if (detached) {
        (void)event_signal(group->state_event, 1);
        object_release(&process->base); // Group membership ownership.
        object_release(&group->base);   // Process membership ownership.
    }
    object_release(&group->base); // Inspection pin.
    if (release_registry) object_release(&release_registry->base);
}

NevaStatus service_process_prepare_fork(NevaThread* parent,
                                        NevaThread* child,
                                        int start_suspended,
                                        neva_handle_t* parent_process_handle) {
    if (!parent || !child || !parent_process_handle) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    *parent_process_handle = NEVA_INVALID_HANDLE;
    if (!parent->service_process || !parent->service_domain) {
        return NEVA_STATUS_OK;
    }
    NevaProcessObject* parent_process = parent->service_process;
    NevaServiceDomain* domain = parent->service_domain;
    NevaProcessObject* process = process_object_create(
        child, domain, start_suspended
            ? NEVA_PROCESS_SUSPENDED : NEVA_PROCESS_RUNNING);
    if (!process) return NEVA_STATUS_NO_MEMORY;
    object_acquire(&process->base); // Unpublished fork transaction ownership.
    process->parent_process_id = parent->id;

    VmQuota zero_quota = { 0 };
    NevaStatus status = domain_reserve_process(domain, &zero_quota, 0);
    if (status != NEVA_STATUS_OK) {
        object_release(&process->base);
        return status;
    }
    int domain_published = 0;
    if (domain_publish_member(domain, child->id) < 0) {
        domain_release_reservation(domain, &zero_quota, 0, child->id);
        object_release(&process->base);
        return NEVA_STATUS_BAD_STATE;
    }
    domain_published = 1;

    NevaProcessGroup* group = process_group_pin(parent_process);
    NevaJobControl* job = group ? group->job_control : NULL;
    uint64_t parent_flags;
    int attached = 0;
    if (group && job) {
        object_acquire(&process->base);
        object_acquire(&group->base);
        uint64_t flags = spinlock_acquire_irqsave(&job->lock);
        parent_flags = spinlock_acquire_irqsave(&parent_process->lock);
        int stable = parent_process->job_group == group
            && !group->retired && group->job_control == job;
        spinlock_release(&parent_process->lock);
        spinlock_irq_restore(parent_flags);
        status = stable ? group_attach_locked(job, group, process, 0)
                        : NEVA_STATUS_STALE;
        spinlock_release(&job->lock);
        spinlock_irq_restore(flags);
        object_release(&group->base); // Inspection pin.
        if (status != NEVA_STATUS_OK) {
            object_release(&process->base);
            object_release(&group->base);
            domain_release_reservation(domain, &zero_quota, 0, child->id);
            object_release(&process->base);
            return status;
        }
        attached = 1;
    }

    status = process_handle_commit_fork(
        parent, child, child->intrinsic_process_handle,
        &parent_process->base, &process->base, parent_process_handle);
    if (status != NEVA_STATUS_OK) {
        if (attached) job_control_detach_exit(process);
        if (domain_published) {
            domain_release_reservation(domain, &zero_quota, 0, child->id);
        }
        object_release(&process->base);
        return status;
    }
    object_acquire(&process->base); // Scheduler lifecycle ownership.
    child->service_process = process;
    child->service_domain = domain;
    child->intrinsic_process_handle = parent->intrinsic_process_handle;
    object_release(&process->base);
    return NEVA_STATUS_OK;
}

void service_process_abort_fork(NevaThread* parent, NevaThread* child,
                                neva_handle_t parent_process_handle) {
    if (!child || !child->service_process || !child->service_domain) return;
    NevaProcessObject* process = child->service_process;
    NevaServiceDomain* domain = child->service_domain;
    job_control_detach_exit(process);
    VmQuota zero_quota = { 0 };
    domain_release_reservation(domain, &zero_quota, 0, child->id);
    child->service_process = NULL;
    child->service_domain = NULL;
    object_release(&process->base);
    if (parent && parent_process_handle) {
        (void)process_handle_release(parent, parent_process_handle);
    }
}

static void process_notify_exit(NevaProcessObject* process) {
    NevaEvent* waiters[PROCESS_EXIT_WAITER_MAX] = { 0 };
    uint64_t flags = spinlock_acquire_irqsave(&process->lock);
    uint32_t waiter_count = process->exit_waiter_count;
    for (uint32_t i = 0; i < waiter_count; i++) {
        waiters[i] = process->exit_waiters[i];
        process->exit_waiters[i] = NULL;
    }
    process->exit_waiter_count = 0;
    spinlock_release(&process->lock);
    spinlock_irq_restore(flags);
    // Capability child-wait matching nests scheduler -> Process. Event
    // notification takes the scheduler lock, so publish only after dropping
    // the Process lock. The reaper's process reference retains state_event.
    (void)event_signal(process->state_event, 1);
    for (uint32_t i = 0; i < waiter_count; i++) {
        (void)event_signal(waiters[i], 1);
        object_release(&waiters[i]->base);
    }
}

void service_process_resources_released(NevaThread* thread) {
    if (!thread || !thread->service_process || !thread->service_domain) return;
    NevaProcessObject* process = thread->service_process;
    int bootstrap_init_died = process == g_bootstrap_init_process;
    device_resource_domain_released((NevaObject*)thread->service_domain);
    service_cancel_calls(thread->id);
    job_control_detach_exit(process);
    process_notify_exit(process);
    domain_release_reservation(thread->service_domain,
                               &process->reserved_quota,
                               process->reserved_handles, thread->id);
    thread->service_process = NULL;
    thread->service_domain = NULL;
    object_release(&process->base);
    if (bootstrap_init_died) {
        g_bootstrap_init_process = NULL;
        LOG_ERROR0("B2_INIT_DEATH_RECOVERY: ENTER\n");
        if (g_init_recovery_handler) g_init_recovery_handler();
    }
}

static int deadline_expired(uint64_t deadline) {
    return deadline != NEVA_DEADLINE_INFINITE
        && deadline <= scheduler_uptime_ms() * 1000000ULL;
}

static void release_payload(NevaServicePort* port, uintptr_t paddr,
                            uint32_t length) {
    if (paddr) ipc_buffer_release(paddr);
    uint64_t flags = spinlock_acquire_irqsave(&g_port_registry_lock);
    if (length <= g_service_payload_bytes) g_service_payload_bytes -= length;
    spinlock_release(&g_port_registry_lock);
    spinlock_irq_restore(flags);
    flags = spinlock_acquire_irqsave(&port->lock);
    if (length <= port->payload_bytes) port->payload_bytes -= length;
    spinlock_release(&port->lock);
    spinlock_irq_restore(flags);
}

static void release_call_resources(NevaServicePort* port,
                                   const ServiceCall* call) {
    if (!call) return;
    release_payload(port, call->payload_paddr, call->payload_length);
    for (uint32_t i = 0; i < NEVA_SERVICE_TRANSFER_MAX; i++) {
        object_release(call->transfer_objects[i]);
    }
}

static void release_borrowed_handles(NevaThread* server) {
    if (!server) return;
    for (uint32_t i = 0; i < NEVA_SERVICE_TRANSFER_MAX; i++) {
        neva_handle_t handle = server->service_borrowed_handles[i];
        server->service_borrowed_handles[i] = NEVA_INVALID_HANDLE;
        if (handle != NEVA_INVALID_HANDLE) {
            (void)process_handle_release(server, handle);
        }
    }
}

static void release_durable_handles(NevaThread* server) {
    if (!server) return;
    for (uint32_t i = 0; i < NEVA_SERVICE_TRANSFER_MAX; i++) {
        neva_handle_t handle = server->service_durable_handles[i];
        server->service_durable_handles[i] = NEVA_INVALID_HANDLE;
        if (handle != NEVA_INVALID_HANDLE) {
            (void)process_handle_release(server, handle);
        }
    }
}

static void forget_durable_handles(NevaThread* server) {
    if (!server) return;
    for (uint32_t i = 0; i < NEVA_SERVICE_TRANSFER_MAX; i++) {
        server->service_durable_handles[i] = NEVA_INVALID_HANDLE;
    }
}

static void abort_received_handles(NevaThread* server) {
    release_borrowed_handles(server);
    release_durable_handles(server);
}

static void notify_kernel_completion(const ServiceCall* call,
                                     NevaStatus status,
                                     NevaThread* server) {
    if (!call || !call->pager_delivery || !call->kernel_completion) return;
    call->kernel_completion(call->kernel_context, status, server);
}

static int pager_fault_record_valid(const NevaPagerFaultV1* fault) {
    if (!fault || fault->magic != NEVA_PAGER_FAULT_MAGIC
        || fault->version != NEVA_PAGER_ABI_VERSION
        || fault->size != sizeof(*fault)) {
        return 0;
    }
    if (fault->fault_cookie == 0 || fault->pager_id == 0
        || fault->pager_generation == 0 || fault->object_id == 0
        || fault->object_generation == 0 || fault->frame_handle != 0
        || fault->reserved0 != 0) {
        return 0;
    }
    if (fault->request == PAGER_REQUEST_PAGE_IN) {
        return fault->access == PAGER_ACCESS_READ
            || fault->access == PAGER_ACCESS_WRITE
            || fault->access == PAGER_ACCESS_EXECUTE;
    }
    return (fault->request == PAGER_REQUEST_DIRTY
            || fault->request == PAGER_REQUEST_WRITEBACK)
        && fault->access == PAGER_ACCESS_WRITE;
}

NevaStatus service_port_enqueue_pager_fault(
        NevaObject* object, uint32_t expected_generation,
        const NevaPagerFaultV1* fault, NevaObject* frame_grant,
        ServiceKernelCallCompletion completion, void* context) {
    int page_in = fault && fault->request == PAGER_REQUEST_PAGE_IN;
    int frame_delivery = fault
        && (fault->request == PAGER_REQUEST_PAGE_IN
            || fault->request == PAGER_REQUEST_WRITEBACK);
    if (!object || object->type != NEVA_OBJECT_SERVICE_PORT
        || expected_generation == 0 || !pager_fault_record_valid(fault)
        || (frame_delivery
            && (!frame_grant
                || frame_grant->type != NEVA_OBJECT_FRAME_GRANT))
        || (!frame_delivery && frame_grant)
        || !completion || !context) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uintptr_t payload = ipc_buffer_allocate();
    if (!payload) return NEVA_STATUS_NO_MEMORY;
    *(NevaPagerFaultV1*)physical_to_kernel(payload) = *fault;

    NevaServicePort* port = (NevaServicePort*)object;
    uint64_t registry_flags = spinlock_acquire_irqsave(&g_port_registry_lock);
    if (sizeof(*fault) > NEVA_SERVICE_GLOBAL_PAYLOAD_MAX
                             - g_service_payload_bytes) {
        spinlock_release(&g_port_registry_lock);
        spinlock_irq_restore(registry_flags);
        ipc_buffer_release(payload);
        return NEVA_STATUS_LIMIT_REACHED;
    }
    g_service_payload_bytes += sizeof(*fault);
    spinlock_release(&g_port_registry_lock);
    spinlock_irq_restore(registry_flags);

    NevaStatus status = NEVA_STATUS_OK;
    NevaEvent* receive_event = NULL;
    uint64_t flags = spinlock_acquire_irqsave(&port->lock);
    NevaServiceBinding* binding = port->current_binding;
    if (!binding || binding->state != NEVA_SERVICE_BINDING_CURRENT) {
        status = NEVA_STATUS_PEER_CLOSED;
    } else if (port->generation != expected_generation
               || binding->generation != expected_generation) {
        status = NEVA_STATUS_STALE;
    } else if (port->queued_calls >= port->queue_limit
               || port->queued_calls + port->inflight_calls
                      >= port->inflight_limit
               || sizeof(*fault) > NEVA_SERVICE_PORT_PAYLOAD_MAX
                                       - port->payload_bytes) {
        status = NEVA_STATUS_LIMIT_REACHED;
    }
    ServiceCall* call = NULL;
    if (status == NEVA_STATUS_OK) {
        for (uint32_t i = 0; i < port->inflight_limit; i++) {
            if (port->calls[i].state == SERVICE_CALL_FREE) {
                call = &port->calls[i];
                break;
            }
        }
        if (!call) status = NEVA_STATUS_LIMIT_REACHED;
    }
    if (status == NEVA_STATUS_OK && port->next_queue_sequence == 0) {
        status = NEVA_STATUS_LIMIT_REACHED;
    }
    if (status == NEVA_STATUS_OK) {
        object_acquire(&port->base);
        uint64_t invocation = port->next_invocation++;
        if (invocation == 0) invocation = port->next_invocation++;
        *call = (ServiceCall){
            .queue_sequence = port->next_queue_sequence++,
            .state = SERVICE_CALL_QUEUED,
            .pager_delivery = 1,
            .durable_transfer_mask = frame_delivery ? 1U : 0U,
            .method = fault->request,
            .remote_object_type = NEVA_OBJECT_PAGER,
            .invocation_id = ((uint64_t)port->generation << 32)
                | (uint32_t)invocation,
            .interface_id = NEVA_PAGER_INTERFACE_ID,
            .object_id = fault->pager_id,
            .transfer_objects = {
                frame_delivery ? object_acquire(frame_grant) : NULL,
                NULL,
            },
            .transfer_rights = {
                HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC
                    | HANDLE_RIGHT_INSPECT,
                0,
            },
            .payload_paddr = payload,
            .payload_length = sizeof(*fault),
            .pager_cookie = page_in ? fault->fault_cookie : 0,
            .kernel_completion = completion,
            .kernel_context = context,
        };
        port->queued_calls++;
        port->payload_bytes += sizeof(*fault);
        if (binding->receive_event) {
            receive_event = (NevaEvent*)object_acquire(
                &binding->receive_event->base);
        }
    }
    spinlock_release(&port->lock);
    spinlock_irq_restore(flags);
    if (status != NEVA_STATUS_OK) {
        release_payload(port, payload, sizeof(*fault));
        return status;
    }
    if (receive_event) {
        (void)event_signal(receive_event, 1);
        object_release(&receive_event->base);
    }
    return NEVA_STATUS_OK;
}

NevaStatus service_port_cancel_pager_fault(NevaObject* object,
                                           uint64_t fault_cookie) {
    if (!object || object->type != NEVA_OBJECT_SERVICE_PORT
        || fault_cookie == 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaServicePort* port = (NevaServicePort*)object;
    ServiceCall cancelled = { 0 };
    uint32_t server_pid = 0;
    uint64_t flags = spinlock_acquire_irqsave(&port->lock);
    for (uint32_t i = 0; i < port->inflight_limit; i++) {
        ServiceCall* call = &port->calls[i];
        if (!call->pager_delivery || call->pager_cookie != fault_cookie
            || (call->state != SERVICE_CALL_QUEUED
                && call->state != SERVICE_CALL_DISPATCHED)) {
            continue;
        }
        cancelled = *call;
        if (call->state == SERVICE_CALL_QUEUED && port->queued_calls > 0) {
            port->queued_calls--;
        } else if (call->state == SERVICE_CALL_DISPATCHED
                   && port->inflight_calls > 0) {
            port->inflight_calls--;
            if (port->current_binding) {
                server_pid = port->current_binding->owner_pid;
            }
        }
        *call = (ServiceCall){ 0 };
        break;
    }
    spinlock_release(&port->lock);
    spinlock_irq_restore(flags);
    if (!cancelled.invocation_id) return NEVA_STATUS_NOT_FOUND;

    NevaThread* server = server_pid ? scheduler_find_by_pid(server_pid) : NULL;
    if (server && server->service_invocation_id == cancelled.invocation_id) {
        ipc_window_unmap(server);
        abort_received_handles(server);
        server->service_binding = NULL;
        server->service_invocation_id = 0;
        server->service_pager_id = 0;
    }
    notify_kernel_completion(&cancelled, NEVA_STATUS_CANCELLED, server);
    release_call_resources(port, &cancelled);
    object_release(&port->base);
    if (server) scheduler_thread_release(server);
    return NEVA_STATUS_OK;
}

static void service_cancel_calls(uint32_t process_id) {
    NevaServicePort* ports[64] = { 0 };
    uint32_t port_count = 0;
    uint64_t registry_flags = spinlock_acquire_irqsave(&g_port_registry_lock);
    for (uint32_t i = 0; i < 64; i++) {
        if (g_ports[i]) {
            ports[port_count++] =
                (NevaServicePort*)object_acquire(&g_ports[i]->base);
        }
    }
    spinlock_release(&g_port_registry_lock);
    spinlock_irq_restore(registry_flags);

    for (uint32_t p = 0; p < port_count; p++) {
        NevaServicePort* port = ports[p];
        ServiceCall cancelled[NEVA_SERVICE_CALLS_PER_PROCESS_MAX] = { 0 };
        uint32_t cancelled_count = 0;
        uint32_t server_pid = 0;
        uint64_t flags = spinlock_acquire_irqsave(&port->lock);
        for (uint32_t i = 0; i < port->inflight_limit; i++) {
            ServiceCall* call = &port->calls[i];
            if (call->state == SERVICE_CALL_FREE
                || call->caller_pid != process_id) {
                continue;
            }
            if (call->state == SERVICE_CALL_QUEUED && port->queued_calls > 0) {
                port->queued_calls--;
            }
            if (call->state == SERVICE_CALL_DISPATCHED
                && port->inflight_calls > 0) {
                port->inflight_calls--;
                if (port->current_binding) {
                    server_pid = port->current_binding->owner_pid;
                }
            }
            if (cancelled_count < NEVA_SERVICE_CALLS_PER_PROCESS_MAX) {
                cancelled[cancelled_count++] = *call;
            }
            *call = (ServiceCall){ 0 };
        }
        spinlock_release(&port->lock);
        spinlock_irq_restore(flags);
        if (server_pid) {
            NevaThread* server = scheduler_find_by_pid(server_pid);
            if (server) {
                ipc_window_unmap(server);
                abort_received_handles(server);
                server->service_binding = NULL;
                server->service_invocation_id = 0;
                server->service_pager_id = 0;
                scheduler_thread_release(server);
            }
        }
        for (uint32_t i = 0; i < cancelled_count; i++) {
            release_call_resources(port, &cancelled[i]);
            object_release(&port->base);
        }
        object_release(&port->base);
    }
}

static void wake_sync_caller(uint32_t pid, NevaStatus status,
                             neva_handle_t reply_handle) {
    NevaThread* caller = scheduler_find_by_pid(pid);
    if (!caller) return;
    TrapFrame* frame = (TrapFrame*)caller->kernel_sp;
    frame->x[0] = (uint64_t)(int64_t)status;
    frame->x[1] = reply_handle;
    scheduler_unblock(caller);
    scheduler_thread_release(caller);
}

static void fail_dispatched_call(NevaServicePort* port,
                                 const ServiceCall* delivered,
                                 NevaStatus status) {
    ServiceCall completed = { 0 };
    uint32_t index = port->inflight_limit;
    uint64_t flags = spinlock_acquire_irqsave(&port->lock);
    for (uint32_t i = 0; i < port->inflight_limit; i++) {
        ServiceCall* call = &port->calls[i];
        if (call->state == SERVICE_CALL_DISPATCHED
            && call->invocation_id == delivered->invocation_id) {
            completed = *call;
            index = i;
            if (call->asynchronous) {
                call->state = SERVICE_CALL_COMPLETED;
                call->result = (uint64_t)(int64_t)status;
            } else {
                *call = (ServiceCall){ 0 };
            }
            if (port->inflight_calls > 0) port->inflight_calls--;
            break;
        }
    }
    spinlock_release(&port->lock);
    spinlock_irq_restore(flags);
    if (index == port->inflight_limit) return;
    if (!completed.asynchronous) {
        notify_kernel_completion(&completed, status, NULL);
        release_call_resources(port, &completed);
        if (!completed.pager_delivery) {
            wake_sync_caller(completed.caller_pid, status,
                             NEVA_INVALID_HANDLE);
        }
        object_release(&port->base);
        return;
    }

    NevaThread* caller = completed.pager_delivery
        ? NULL : scheduler_find_by_pid(completed.caller_pid);
    if (!caller) {
        service_cancel_calls(completed.caller_pid);
        return;
    }
    if (caller->state == THREAD_BLOCKED
        && caller->ipc_state == IPC_ASYNC_WAITING
        && (caller->ipc_wait_slot == 0xFF
            || caller->ipc_wait_slot == completed.async_slot)) {
        ServiceCall ready = { 0 };
        flags = spinlock_acquire_irqsave(&port->lock);
        ServiceCall* call = &port->calls[index];
        if (call->state == SERVICE_CALL_COMPLETED
            && call->invocation_id == completed.invocation_id) {
            ready = *call;
            *call = (ServiceCall){ 0 };
        }
        spinlock_release(&port->lock);
        spinlock_irq_restore(flags);
        if (ready.invocation_id) {
            TrapFrame* caller_frame = (TrapFrame*)caller->kernel_sp;
            caller_frame->x[0] = ready.async_slot;
            caller_frame->x[1] = ready.result;
            caller_frame->x[2] = NEVA_INVALID_HANDLE;
            caller->ipc_state = IPC_NONE;
            caller->ipc_wait_slot = 0xFF;
            release_call_resources(port, &ready);
            object_release(&port->base);
            scheduler_unblock(caller);
        }
    }
    scheduler_thread_release(caller);
}

static void retire_binding(NevaServiceBinding* binding) {
    if (!binding || !binding->port) return;
    NevaServicePort* port = binding->port;
    uint32_t wake_pids[NEVA_SERVICE_INFLIGHT_MAX] = { 0 };
    NevaStatus wake_status[NEVA_SERVICE_INFLIGHT_MAX] = { 0 };
    ServiceCall completed_sync[NEVA_SERVICE_INFLIGHT_MAX] = { 0 };
    uint32_t wake_count = 0;
    uint32_t release_refs = 0;
    uint32_t async_indices[NEVA_SERVICE_INFLIGHT_MAX] = { 0 };
    uint64_t async_invocations[NEVA_SERVICE_INFLIGHT_MAX] = { 0 };
    uint32_t async_count = 0;

    uint64_t flags = spinlock_acquire_irqsave(&port->lock);
    if (binding->state != NEVA_SERVICE_BINDING_CURRENT
        || port->current_binding != binding
        || binding->generation != port->generation) {
        spinlock_release(&port->lock);
        spinlock_irq_restore(flags);
        return;
    }
    binding->state = NEVA_SERVICE_BINDING_RETIRED;
    port->current_binding = NULL;
    for (uint32_t i = 0; i < port->inflight_limit; i++) {
        ServiceCall* call = &port->calls[i];
        int retire = call->state == SERVICE_CALL_DISPATCHED
            && call->binding_generation == binding->generation;
        if (!retire && call->state == SERVICE_CALL_QUEUED
            && (((port->flags & NEVA_SERVICE_PORT_FLAG_ACTIVATABLE) == 0)
                || call->pager_delivery)) {
            retire = 1;
        }
        if (!retire) continue;
        if (call->state == SERVICE_CALL_QUEUED && port->queued_calls > 0) {
            port->queued_calls--;
        }
        if (call->state == SERVICE_CALL_DISPATCHED && port->inflight_calls > 0) {
            port->inflight_calls--;
        }
        NevaStatus result = call->state == SERVICE_CALL_DISPATCHED
            ? NEVA_STATUS_PEER_RESTARTED : NEVA_STATUS_PEER_CLOSED;
        if (call->asynchronous) {
            call->state = SERVICE_CALL_COMPLETED;
            call->result = (uint64_t)(int64_t)result;
            async_indices[async_count] = i;
            async_invocations[async_count] = call->invocation_id;
            async_count++;
        } else {
            wake_pids[wake_count] = call->caller_pid;
            wake_status[wake_count] = result;
            completed_sync[wake_count] = *call;
            wake_count++;
            *call = (ServiceCall){ 0 };
            release_refs++;
        }
    }
    spinlock_release(&port->lock);
    spinlock_irq_restore(flags);
    if (binding->peer_event) {
        (void)event_complete(
            binding->peer_event,
            (port->flags & NEVA_SERVICE_PORT_FLAG_ACTIVATABLE) != 0
                ? NEVA_STATUS_PEER_RESTARTED : NEVA_STATUS_PEER_CLOSED);
    }
    NevaThread* server = scheduler_find_by_pid(binding->owner_pid);
    if (server && server->service_binding == binding) {
        ipc_window_unmap(server);
        abort_received_handles(server);
        server->service_binding = NULL;
        server->service_invocation_id = 0;
        server->service_pager_id = 0;
    }
    for (uint32_t i = 0; i < wake_count; i++) {
        notify_kernel_completion(&completed_sync[i], wake_status[i], server);
        release_call_resources(port, &completed_sync[i]);
        if (!completed_sync[i].pager_delivery) {
            wake_sync_caller(wake_pids[i], wake_status[i],
                             NEVA_INVALID_HANDLE);
        }
    }
    if (server) scheduler_thread_release(server);
    while (release_refs-- > 0) object_release(&port->base);
    for (uint32_t i = 0; i < async_count; i++) {
        NevaThread* caller = NULL;
        flags = spinlock_acquire_irqsave(&port->lock);
        ServiceCall* call = &port->calls[async_indices[i]];
        uint32_t caller_pid = call->state == SERVICE_CALL_COMPLETED
                && call->invocation_id == async_invocations[i]
            ? call->caller_pid : 0;
        uint8_t slot = call->async_slot;
        spinlock_release(&port->lock);
        spinlock_irq_restore(flags);
        if (caller_pid) caller = scheduler_find_by_pid(caller_pid);
        if (!caller) continue;
        if (caller->state == THREAD_BLOCKED
            && caller->ipc_state == IPC_ASYNC_WAITING
            && (caller->ipc_wait_slot == 0xFF
                || caller->ipc_wait_slot == slot)) {
            ServiceCall completed = { 0 };
            flags = spinlock_acquire_irqsave(&port->lock);
            call = &port->calls[async_indices[i]];
            if (call->state == SERVICE_CALL_COMPLETED
                && call->invocation_id == async_invocations[i]) {
                completed = *call;
                *call = (ServiceCall){ 0 };
            }
            spinlock_release(&port->lock);
            spinlock_irq_restore(flags);
            if (completed.invocation_id) {
                TrapFrame* frame = (TrapFrame*)caller->kernel_sp;
                frame->x[0] = completed.async_slot;
                frame->x[1] = completed.result;
                frame->x[2] = NEVA_INVALID_HANDLE;
                caller->ipc_state = IPC_NONE;
                caller->ipc_wait_slot = 0xFF;
                release_call_resources(port, &completed);
                object_release(&port->base);
                scheduler_unblock(caller);
            }
        }
        scheduler_thread_release(caller);
    }
}

static uint64_t port_rpc(NevaObject* object, const NevaMessage* message) {
    NevaServicePort* port = (NevaServicePort*)object;
    if (!message || !message->caller) {
        return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (message->method == SERVICE_PORT_RPC_QUERY) {
        NevaServicePortInfoV1 info;
        uint64_t flags = spinlock_acquire_irqsave(&port->lock);
        info = (NevaServicePortInfoV1){
            .magic = NEVA_SERVICE_PORT_MAGIC,
            .version = NEVA_SERVICE_ABI_VERSION,
            .size = sizeof(info),
            .generation = port->generation,
            .flags = port->flags,
            .queued_calls = port->queued_calls,
            .inflight_calls = port->inflight_calls,
            .queue_limit = port->queue_limit,
            .inflight_limit = port->inflight_limit,
        };
        spinlock_release(&port->lock);
        spinlock_irq_restore(flags);
        return copy_to_rpc(message, (uintptr_t)message->arg0, &info,
                           sizeof(info)) < 0
            ? (uint64_t)(int64_t)NEVA_STATUS_FAULT : NEVA_STATUS_OK;
    }
    if (message->method == SERVICE_PORT_RPC_COUNT_REMOTE) {
        // The ServicePort authority belongs to its provider, not its clients.
        // Dup/fork share remote objects. Pending calls keep the logical endpoint
        // live until their operation finishes, even if its last handle closes.
        uint64_t count = 0;
        uint64_t flags = spinlock_acquire_irqsave(&port->lock);
        for (NevaRemoteObject* remote = port->remotes; remote; remote = remote->next) {
            if (remote->object_id == message->arg0 && remote->base.type == message->arg1) count++;
        }
        for (uint32_t i = 0; i < port->inflight_limit; i++) {
            ServiceCall* call = &port->calls[i];
            if (call->state != SERVICE_CALL_FREE && call->object_id == message->arg0
                && call->remote_object_type == message->arg1) count++;
        }
        spinlock_release(&port->lock);
        spinlock_irq_restore(flags);
        return count;
    }
    if (message->method == SERVICE_PORT_RPC_MINT_REMOTE) {
        if (message->arg1 != sizeof(NevaRemoteMintV1)) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaRemoteMintV1 mint;
        if (copy_from_rpc(message, &mint, (uintptr_t)message->arg0,
                          sizeof(mint)) < 0) {
            return (uint64_t)(int64_t)NEVA_STATUS_FAULT;
        }
        if (mint.magic != NEVA_REMOTE_MINT_MAGIC
            || mint.version != NEVA_SERVICE_ABI_VERSION
            || mint.size != sizeof(mint) || mint.rights == 0
            || (mint.flags & ~NEVA_REMOTE_FLAGS_MASK) != 0
            || mint.interface_id != port->interface_id || mint.reserved != 0) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaRemoteObject* remote = (NevaRemoteObject*)kmalloc(sizeof(*remote));
        if (!remote) return (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
        object_init_typed(&remote->base, &remote_vtable,
                          NEVA_OBJECT_REMOTE_OBJECT);
        remote->port = (NevaServicePort*)object_acquire(&port->base);
        remote->interface_id = port->interface_id;
        remote->object_id = 0;
        remote->method_rights = mint.rights;
        remote->flags = mint.flags;
        uint64_t flags = spinlock_acquire_irqsave(&port->lock);
        remote->next = port->remotes;
        port->remotes = remote;
        spinlock_release(&port->lock);
        spinlock_irq_restore(flags);
        uint32_t rights = HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC
            | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_TRANSFER;
        neva_handle_t handle = process_handle_register(message->caller,
                                                        &remote->base, rights);
        if (handle == NEVA_INVALID_HANDLE) {
            remote_destroy(&remote->base);
            return (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
        }
        return handle;
    }
    if (message->method == SERVICE_PORT_RPC_MINT_REMOTE_V2) {
        if (message->arg1 != sizeof(NevaRemoteMintV2)) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaRemoteMintV2 mint;
        if (copy_from_rpc(message, &mint, (uintptr_t)message->arg0,
                          sizeof(mint)) < 0) {
            return (uint64_t)(int64_t)NEVA_STATUS_FAULT;
        }
        if (mint.magic != NEVA_REMOTE_MINT_MAGIC
            || mint.version != NEVA_SERVICE_ABI_VERSION
            || mint.size != sizeof(mint) || mint.rights == 0
            || (mint.flags & ~NEVA_REMOTE_FLAGS_MASK) != 0
            || !remote_type_matches_interface(mint.object_type,
                                              mint.interface_id)
            || mint.object_id == 0 || mint.reserved0 != 0
            || mint.reserved1 != 0) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaRemoteObject* remote = (NevaRemoteObject*)kmalloc(sizeof(*remote));
        if (!remote) return (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
        object_init_typed(&remote->base, &remote_vtable,
                          (NevaObjectType)mint.object_type);
        remote->port = (NevaServicePort*)object_acquire(&port->base);
        remote->interface_id = mint.interface_id;
        remote->object_id = mint.object_id;
        remote->method_rights = mint.rights;
        remote->flags = mint.flags;
        uint64_t flags = spinlock_acquire_irqsave(&port->lock);
        remote->next = port->remotes;
        port->remotes = remote;
        spinlock_release(&port->lock);
        spinlock_irq_restore(flags);
        uint32_t rights = HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC
            | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_TRANSFER;
        neva_handle_t handle = process_handle_register(message->caller,
                                                        &remote->base, rights);
        if (handle == NEVA_INVALID_HANDLE) {
            remote_destroy(&remote->base);
            return (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
        }
        return handle;
    }
    if (message->method == SERVICE_PORT_RPC_BIND) {
        if (message->arg1 != sizeof(NevaServicePortBindV1)) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaServicePortBindV1 bind;
        if (copy_from_rpc(message, &bind, (uintptr_t)message->arg0,
                          sizeof(bind)) < 0) {
            return (uint64_t)(int64_t)NEVA_STATUS_FAULT;
        }
        if (bind.magic != NEVA_SERVICE_BIND_MAGIC
            || bind.version != NEVA_SERVICE_ABI_VERSION
            || bind.size != sizeof(bind) || bind.flags != 0
            || bind.reserved[0] != 0 || bind.reserved[1] != 0) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaObject* domain_object = process_handle_acquire_typed(
            message->caller, bind.domain_handle, HANDLE_RIGHT_ADMIN,
            NEVA_OBJECT_SERVICE_DOMAIN, NULL);
        NevaObject* event_object = NULL;
        if (bind.receive_event_handle != NEVA_INVALID_HANDLE) {
            event_object = process_handle_acquire_typed(
                message->caller, bind.receive_event_handle, HANDLE_RIGHT_WRITE,
                NEVA_OBJECT_EVENT, NULL);
        } else {
            NevaEvent* internal_event = event_create(0, 1);
            if (internal_event) {
                event_object = object_acquire(&internal_event->base);
            }
        }
        if (!domain_object || !event_object
            || message->caller->service_domain
                   != (NevaServiceDomain*)domain_object) {
            object_release(domain_object);
            object_release(event_object);
            return (uint64_t)(int64_t)NEVA_STATUS_ACCESS_DENIED;
        }
        NevaServiceBinding* binding =
            (NevaServiceBinding*)kmalloc(sizeof(*binding));
        if (!binding) {
            object_release(domain_object);
            object_release(event_object);
            return (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
        }
        object_init_typed(&binding->base, &binding_vtable,
                          NEVA_OBJECT_SERVICE_BINDING);
        binding->port = (NevaServicePort*)object_acquire(&port->base);
        binding->domain = (NevaServiceDomain*)domain_object;
        binding->receive_event = (NevaEvent*)event_object;
        binding->peer_event = NULL;
        binding->owner_pid = message->caller->id;
        binding->state = NEVA_SERVICE_BINDING_CURRENT;

        neva_handle_t handle = process_handle_register(
            message->caller, &binding->base,
            HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC
                | HANDLE_RIGHT_ADMIN | HANDLE_RIGHT_INSPECT);
        if (handle == NEVA_INVALID_HANDLE) {
            binding_destroy(&binding->base);
            return (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
        }

        uint64_t flags = spinlock_acquire_irqsave(&port->lock);
        int occupied = port->current_binding != NULL;
        if (occupied || bind.expected_generation != port->generation) {
            spinlock_release(&port->lock);
            spinlock_irq_restore(flags);
            (void)process_handle_release(message->caller, handle);
            return (uint64_t)(int64_t)(occupied
                ? NEVA_STATUS_BUSY : NEVA_STATUS_STALE);
        }
        port->generation++;
        if (port->generation == 0) port->generation = 1;
        binding->generation = port->generation;
        port->current_binding = binding;
        spinlock_release(&port->lock);
        spinlock_irq_restore(flags);
        return handle;
    }
    return (uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED;
}

static uint64_t remote_rpc(NevaObject* object, const NevaMessage* message) {
    NevaRemoteObject* remote = (NevaRemoteObject*)object;
    if (message && message->caller && (message->method == REMOTE_OBJECT_RPC_GET_OPEN_FLAGS
        || message->method == REMOTE_OBJECT_RPC_SET_OPEN_FLAGS)) {
        if ((remote->base.type != NEVA_OBJECT_PTY_MASTER && remote->base.type != NEVA_OBJECT_PTY_SLAVE)
            || message->arg1 || message->arg2 || (message->arg0 & ~NEVA_REMOTE_OPEN_NONBLOCK)) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        uint64_t flags = spinlock_acquire_irqsave(&remote->port->lock);
        if (message->method == REMOTE_OBJECT_RPC_SET_OPEN_FLAGS) remote->open_flags = (uint32_t)message->arg0;
        uint32_t result = remote->open_flags;
        spinlock_release(&remote->port->lock);
        spinlock_irq_restore(flags);
        return result;
    }
    if (!message || !message->caller || message->method != REMOTE_OBJECT_RPC_QUERY) {
        return (uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED;
    }
    if (message->arg1 == sizeof(NevaRemoteObjectInfoV2)) {
        NevaRemoteObjectInfoV2 info = {
            .magic = NEVA_REMOTE_INFO_MAGIC,
            .version = NEVA_SERVICE_ABI_VERSION,
            .size = sizeof(info),
            .generation = remote->port->generation,
            .rights = remote->method_rights,
            .flags = remote->flags,
            .object_type = remote->base.type,
            .interface_id = remote->interface_id,
            .object_id = remote->object_id,
        };
        return copy_to_rpc(message, (uintptr_t)message->arg0, &info,
                           sizeof(info)) < 0
            ? (uint64_t)(int64_t)NEVA_STATUS_FAULT : NEVA_STATUS_OK;
    }
    if (message->arg1 != sizeof(NevaRemoteObjectInfoV1)) {
        return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaRemoteObjectInfoV1 info = {
        .magic = NEVA_REMOTE_INFO_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(info),
        .generation = remote->port->generation,
        .rights = remote->method_rights,
        .flags = remote->flags,
        .interface_id = remote->interface_id,
    };
    return copy_to_rpc(message, (uintptr_t)message->arg0, &info, sizeof(info)) < 0
        ? (uint64_t)(int64_t)NEVA_STATUS_FAULT : NEVA_STATUS_OK;
}

static uint64_t binding_rpc(NevaObject* object, const NevaMessage* message) {
    NevaServiceBinding* binding = (NevaServiceBinding*)object;
    if (!message || !message->caller || message->caller->id != binding->owner_pid) {
        return (uint64_t)(int64_t)NEVA_STATUS_ACCESS_DENIED;
    }
    if (message->method == SERVICE_BINDING_RPC_UNBIND) {
        if (binding->state != NEVA_SERVICE_BINDING_CURRENT
            || binding->generation != binding->port->generation) {
            return (uint64_t)(int64_t)NEVA_STATUS_STALE;
        }
        retire_binding(binding);
        return NEVA_STATUS_OK;
    }
    if (message->method == SERVICE_BINDING_RPC_QUERY) {
        NevaServiceBindingInfoV1 info = {
            .magic = NEVA_BINDING_INFO_MAGIC,
            .version = NEVA_SERVICE_ABI_VERSION,
            .size = sizeof(info),
            .generation = binding->generation,
            .state = binding->state,
            .domain_id = binding->domain->domain_id,
            .inflight_calls = binding->port->inflight_calls,
        };
        return copy_to_rpc(message, (uintptr_t)message->arg0, &info,
                           sizeof(info)) < 0
            ? (uint64_t)(int64_t)NEVA_STATUS_FAULT : NEVA_STATUS_OK;
    }
    if (message->method == SERVICE_BINDING_RPC_REGISTER_PEER_EVENT) {
        if (message->arg1 != 0 || message->arg2 != 0) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaObject* event_object = process_handle_acquire_typed(
            message->caller, (neva_handle_t)message->arg0,
            HANDLE_RIGHT_WRITE, NEVA_OBJECT_EVENT, NULL);
        if (!event_object) {
            return (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
        }
        uint64_t flags = spinlock_acquire_irqsave(&binding->port->lock);
        NevaStatus status = NEVA_STATUS_OK;
        if (binding->state != NEVA_SERVICE_BINDING_CURRENT
            || binding->port->current_binding != binding
            || binding->generation != binding->port->generation) {
            status = NEVA_STATUS_STALE;
        } else if (binding->peer_event) {
            status = NEVA_STATUS_ALREADY_EXISTS;
        } else {
            binding->peer_event = (NevaEvent*)event_object;
            event_object = NULL;
        }
        spinlock_release(&binding->port->lock);
        spinlock_irq_restore(flags);
        object_release(event_object);
        return (uint64_t)(int64_t)status;
    }
    return (uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED;
}

static void port_destroy(NevaObject* object) {
    NevaServicePort* port = (NevaServicePort*)object;
    uint64_t flags = spinlock_acquire_irqsave(&g_port_registry_lock);
    for (uint32_t i = 0; i < 64; i++) {
        if (g_ports[i] == port) g_ports[i] = NULL;
    }
    spinlock_release(&g_port_registry_lock);
    spinlock_irq_restore(flags);
    if (port->factory) {
        NevaProcessFactory* factory = port->factory;
        flags = spinlock_acquire_irqsave(&port->factory->lock);
        if (port->factory->port_count > 0) port->factory->port_count--;
        spinlock_release(&port->factory->lock);
        spinlock_irq_restore(flags);
        object_release(&factory->base);
    }
    if (port->activation_event) object_release(&port->activation_event->base);
    kfree(port->calls);
    kfree(port);
}

static void remote_destroy(NevaObject* object) {
    NevaRemoteObject* remote = (NevaRemoteObject*)object;
    NevaServicePort* port = remote->port;
    NevaEvent* event = NULL;
    uint64_t flags = spinlock_acquire_irqsave(&port->lock);
    NevaRemoteObject** link = &port->remotes;
    while (*link && *link != remote) link = &(*link)->next;
    if (*link) *link = remote->next;
    if (port->current_binding && port->current_binding->receive_event) {
        event = (NevaEvent*)object_acquire(&port->current_binding->receive_event->base);
    }
    spinlock_release(&port->lock);
    spinlock_irq_restore(flags);
    if (event) { (void)event_signal(event, 1); object_release(&event->base); }
    object_release(&port->base);
    kfree(remote);
}

static void binding_destroy(NevaObject* object) {
    NevaServiceBinding* binding = (NevaServiceBinding*)object;
    retire_binding(binding);
    object_release(&binding->port->base);
    object_release(&binding->domain->base);
    if (binding->receive_event) object_release(&binding->receive_event->base);
    if (binding->peer_event) object_release(&binding->peer_event->base);
    kfree(binding);
}

int service_syscall_call(TrapFrame* frame, NevaThread* caller, int asynchronous,
                         int paired_transfer) {
    if (!frame || !caller || frame->x[0] > UINT32_MAX
        || frame->x[1] == 0 || frame->x[1] > 32
        || frame->x[5] > NEVA_SERVICE_PAYLOAD_MAX
        || (paired_transfer && (frame->x[7] == 0 || frame->x[7] > UINT32_MAX
                                || frame->x[7] == frame->x[4]))
        || deadline_expired(frame->x[6])) {
        frame->x[0] = (uint64_t)(int64_t)(deadline_expired(frame->x[6])
            ? NEVA_STATUS_TIMED_OUT : NEVA_STATUS_INVALID_ARGUMENT);
        return 0;
    }
    NevaObject* object = process_handle_acquire(
        caller, (neva_handle_t)frame->x[0], HANDLE_RIGHT_WRITE, NULL);
    if (!object || !remote_type_valid(object->type)) {
        object_release(object);
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
        return 0;
    }
    NevaRemoteObject* remote = (NevaRemoteObject*)object;
    if (!remote_type_matches_interface(remote->base.type,
                                       remote->interface_id)) {
        object_release(object);
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
        return 0;
    }
    if ((remote->method_rights & (1U << (frame->x[1] - 1U))) == 0
        || (asynchronous
            && (remote->flags & NEVA_REMOTE_FLAG_ALLOW_ASYNC) == 0)) {
        object_release(object);
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_ACCESS_DENIED;
        return 0;
    }

    neva_handle_t transfers[NEVA_SERVICE_TRANSFER_MAX] = {
        (neva_handle_t)frame->x[4],
        paired_transfer ? (neva_handle_t)frame->x[7] : NEVA_INVALID_HANDLE,
    };
    uint32_t transfer_rights[NEVA_SERVICE_TRANSFER_MAX] = { 0 };
    uint32_t transfer_flags[NEVA_SERVICE_TRANSFER_MAX] = { 0 };
    NevaObject* transfer_objects[NEVA_SERVICE_TRANSFER_MAX] = { 0 };
    for (uint32_t i = 0; i < NEVA_SERVICE_TRANSFER_MAX; i++) {
        if (transfers[i] == NEVA_INVALID_HANDLE) continue;
        transfer_objects[i] = process_handle_acquire(
            caller, transfers[i], HANDLE_RIGHT_TRANSFER, &transfer_rights[i]);
        if (!transfer_objects[i]
            || process_handle_get_flags(caller, transfers[i],
                                        &transfer_flags[i]) != NEVA_STATUS_OK) {
            for (uint32_t j = 0; j <= i; j++) {
                object_release(transfer_objects[j]);
            }
            object_release(object);
            frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
            return 0;
        }
    }
    uint32_t payload_length = (uint32_t)frame->x[5];
    uintptr_t payload = 0;
    if (payload_length > 0) {
        payload = ipc_buffer_allocate();
        if (!payload
            || copy_from_user(caller->address_space, physical_to_kernel(payload),
                              (uintptr_t)frame->x[2], payload_length) < 0) {
            ipc_buffer_release(payload);
            for (uint32_t i = 0; i < NEVA_SERVICE_TRANSFER_MAX; i++) {
                object_release(transfer_objects[i]);
            }
            object_release(object);
            frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_FAULT;
            return 0;
        }
    }
    if (paired_transfer
        && !service_pair_payload_valid(payload, payload_length,
                                       transfers[0], transfers[1])) {
        ipc_buffer_release(payload);
        for (uint32_t i = 0; i < NEVA_SERVICE_TRANSFER_MAX; i++) {
            object_release(transfer_objects[i]);
        }
        object_release(object);
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        return 0;
    }
    NevaServicePort* port = remote->port;
    uint64_t registry_flags = spinlock_acquire_irqsave(&g_port_registry_lock);
    if (payload_length > NEVA_SERVICE_GLOBAL_PAYLOAD_MAX
                           - g_service_payload_bytes) {
        spinlock_release(&g_port_registry_lock);
        spinlock_irq_restore(registry_flags);
        ipc_buffer_release(payload);
        for (uint32_t i = 0; i < NEVA_SERVICE_TRANSFER_MAX; i++) {
            object_release(transfer_objects[i]);
        }
        object_release(object);
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_LIMIT_REACHED;
        return 0;
    }
    g_service_payload_bytes += payload_length;
    spinlock_release(&g_port_registry_lock);
    spinlock_irq_restore(registry_flags);

    if (!asynchronous) {
        scheduler_block_thread_until(caller, BLOCK_REASON_IPC_CALL,
                                     frame->x[6]);
    }
    NevaStatus status = NEVA_STATUS_OK;
    int activation = 0;
    NevaEvent* receive_event = NULL;
    uint8_t async_slot = 0;
    uint64_t flags = spinlock_acquire_irqsave(&port->lock);
    uint32_t caller_calls = 0;
    uint8_t used_slots = 0;
    for (uint32_t i = 0; i < port->inflight_limit; i++) {
        if (port->calls[i].state != SERVICE_CALL_FREE
            && port->calls[i].caller_pid == caller->id) {
            caller_calls++;
            if (port->calls[i].asynchronous) {
                used_slots |= (uint8_t)(1U << port->calls[i].async_slot);
            }
        }
    }
    if (caller_calls >= NEVA_SERVICE_CALLS_PER_PROCESS_MAX) {
        status = NEVA_STATUS_LIMIT_REACHED;
    } else if (!port->current_binding
               && (port->flags & NEVA_SERVICE_PORT_FLAG_ACTIVATABLE) == 0) {
        status = NEVA_STATUS_PEER_CLOSED;
    } else if (port->queued_calls >= port->queue_limit
               || port->queued_calls + port->inflight_calls
                      >= port->inflight_limit
               || payload_length > NEVA_SERVICE_PORT_PAYLOAD_MAX
                                       - port->payload_bytes) {
        status = NEVA_STATUS_LIMIT_REACHED;
    }
    ServiceCall* call = NULL;
    if (status == NEVA_STATUS_OK) {
        for (uint32_t i = 0; i < port->inflight_limit; i++) {
            if (port->calls[i].state == SERVICE_CALL_FREE) {
                call = &port->calls[i];
                break;
            }
        }
        if (!call) status = NEVA_STATUS_LIMIT_REACHED;
    }
    if (status == NEVA_STATUS_OK && asynchronous) {
        while (async_slot < NEVA_SERVICE_CALLS_PER_PROCESS_MAX
               && (used_slots & (1U << async_slot)) != 0) {
            async_slot++;
        }
        if (async_slot >= NEVA_SERVICE_CALLS_PER_PROCESS_MAX) {
            status = NEVA_STATUS_LIMIT_REACHED;
        }
    }
    if (status == NEVA_STATUS_OK && port->next_queue_sequence == 0) {
        status = NEVA_STATUS_LIMIT_REACHED;
    }
    if (status == NEVA_STATUS_OK) {
        object_acquire(&port->base); // Queue ownership.
        uint64_t invocation = port->next_invocation++;
        if (invocation == 0) invocation = port->next_invocation++;
        *call = (ServiceCall){
            .queue_sequence = port->next_queue_sequence++,
            .state = SERVICE_CALL_QUEUED,
            .asynchronous = (uint8_t)asynchronous,
            .async_slot = async_slot,
            .caller_pid = caller->id,
            .method = (uint32_t)frame->x[1],
            .remote_object_type = remote->base.type,
            .invocation_id = ((uint64_t)port->generation << 32)
                | (uint32_t)invocation,
            .interface_id = remote->interface_id,
            .object_id = remote->object_id,
            .arg0 = frame->x[2],
            .arg1 = frame->x[3],
            .transfer_objects = {
                transfer_objects[0], transfer_objects[1],
            },
            .transfer_rights = {
                transfer_rights[0], transfer_rights[1],
            },
            .transfer_flags = {
                transfer_flags[0], transfer_flags[1],
            },
            .payload_paddr = payload,
            .payload_user_vaddr = (uintptr_t)frame->x[2],
            .payload_length = payload_length,
        };
        port->queued_calls++;
        port->payload_bytes += payload_length;
        activation = !port->current_binding;
        if (port->current_binding && port->current_binding->receive_event) {
            receive_event = (NevaEvent*)object_acquire(
                &port->current_binding->receive_event->base);
        }
    }
    spinlock_release(&port->lock);
    spinlock_irq_restore(flags);
    object_release(object);
    if (status != NEVA_STATUS_OK) {
        if (!asynchronous) scheduler_cancel_current_block(caller);
        for (uint32_t i = 0; i < NEVA_SERVICE_TRANSFER_MAX; i++) {
            object_release(transfer_objects[i]);
        }
        release_payload(port, payload, payload_length);
        frame->x[0] = (uint64_t)(int64_t)status;
        return 0;
    }
    for (uint32_t i = 0; i < NEVA_SERVICE_TRANSFER_MAX; i++) {
        if (transfers[i] == NEVA_INVALID_HANDLE) continue;
        // Admission, not server receive, is the ownership boundary. The call's
        // pinned object reference now carries the capability until completion.
        (void)process_handle_release(caller, transfers[i]);
    }
    if (activation && port->activation_event) {
        (void)event_signal(port->activation_event, 1);
    }
    if (receive_event) {
        (void)event_signal(receive_event, 1);
        object_release(&receive_event->base);
    }
    if (asynchronous) {
        frame->x[0] = async_slot;
        return 0;
    }
    return 1;
}

int service_syscall_recv(TrapFrame* frame, NevaThread* server) {
    if (!frame || !server || frame->x[0] > UINT32_MAX
        || deadline_expired(frame->x[1])) {
        frame->x[0] = (uint64_t)(int64_t)(deadline_expired(frame->x[1])
            ? NEVA_STATUS_TIMED_OUT : NEVA_STATUS_INVALID_ARGUMENT);
        return 0;
    }
    NevaObject* object = process_handle_acquire_typed(
        server, (neva_handle_t)frame->x[0], HANDLE_RIGHT_READ,
        NEVA_OBJECT_SERVICE_BINDING, NULL);
    if (!object) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
        return 0;
    }
    NevaServiceBinding* binding = (NevaServiceBinding*)object;
    NevaServicePort* port = binding->port;
    ServiceCall delivered = { 0 };
    if (server->service_binding) {
        object_release(object);
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BUSY;
        return 0;
    }
    uint64_t flags = spinlock_acquire_irqsave(&port->lock);
    if (binding->owner_pid != server->id
        || binding->state != NEVA_SERVICE_BINDING_CURRENT
        || port->current_binding != binding
        || binding->generation != port->generation) {
        spinlock_release(&port->lock);
        spinlock_irq_restore(flags);
        object_release(object);
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_STALE;
        return 0;
    }
    uint32_t queued_index = service_queue_oldest_index(
        port->calls, sizeof(*port->calls), port->inflight_limit);
    ServiceCall* call = queued_index == SERVICE_QUEUE_INDEX_NONE
        ? NULL : &port->calls[queued_index];
    if (!call) {
        spinlock_release(&port->lock);
        spinlock_irq_restore(flags);
        uint64_t deadline = frame->x[1];
        frame->x[1] = 0;
        frame->x[2] = 0;
        frame->x[3] = 0;
        frame->x[4] = 0;
        frame->x[5] = 0;
        frame->x[6] = 0;
        frame->x[7] = 0;
        frame->x[8] = 0;
        frame->x[9] = 0;
        frame->x[10] = 0;
        frame->x[11] = 0;
        int blocked = 0;
        NevaStatus wait_status = event_wait(
            binding->receive_event, server, deadline, 0, frame, &blocked);
        object_release(object);
        if (blocked) return 1;
        frame->x[0] = (uint64_t)(int64_t)(wait_status == NEVA_STATUS_OK
            ? NEVA_STATUS_WOULD_BLOCK : wait_status);
        return 0;
    }
    call->queue_sequence = 0;
    call->state = SERVICE_CALL_DISPATCHED;
    call->binding_generation = binding->generation;
    port->queued_calls--;
    port->inflight_calls++;
    delivered = *call;
    spinlock_release(&port->lock);
    spinlock_irq_restore(flags);

    NevaThread* caller = delivered.pager_delivery
        ? NULL : scheduler_find_by_pid(delivered.caller_pid);
    if (!delivered.pager_delivery && !caller) {
        fail_dispatched_call(port, &delivered, NEVA_STATUS_CANCELLED);
        object_release(object);
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_CANCELLED;
        return 0;
    }
    neva_handle_t received[NEVA_SERVICE_TRANSFER_MAX] = { 0 };
    for (uint32_t i = 0; i < NEVA_SERVICE_TRANSFER_MAX; i++) {
        if (!delivered.transfer_objects[i]) continue;
        received[i] = process_handle_register(
            server, delivered.transfer_objects[i],
            delivered.transfer_rights[i] & ~HANDLE_RIGHT_TRANSFER);
        if (received[i] != NEVA_INVALID_HANDLE
            && process_handle_set_flags(server, received[i],
                                        delivered.transfer_flags[i])
                   != NEVA_STATUS_OK) {
            (void)process_handle_release(server, received[i]);
            received[i] = NEVA_INVALID_HANDLE;
        }
        if (received[i] == NEVA_INVALID_HANDLE) {
            for (uint32_t j = 0; j < i; j++) {
                if (received[j] != NEVA_INVALID_HANDLE) {
                    (void)process_handle_release(server, received[j]);
                }
            }
            if (caller) scheduler_thread_release(caller);
            fail_dispatched_call(port, &delivered, NEVA_STATUS_NO_MEMORY);
            object_release(object);
            frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
            return 0;
        }
    }
    if (delivered.pager_delivery) {
        NevaPagerFaultV1* fault = delivered.payload_paddr
            ? physical_to_kernel(delivered.payload_paddr) : NULL;
        if (!pager_fault_record_valid(fault)
            || delivered.payload_length != sizeof(*fault)
            || ((fault->request == PAGER_REQUEST_PAGE_IN
                 || fault->request == PAGER_REQUEST_WRITEBACK)
                && received[0] == NEVA_INVALID_HANDLE)
            || (fault->request != PAGER_REQUEST_PAGE_IN
                && fault->request != PAGER_REQUEST_WRITEBACK
                && received[0] != NEVA_INVALID_HANDLE)) {
            for (uint32_t i = 0; i < NEVA_SERVICE_TRANSFER_MAX; i++) {
                if (received[i] != NEVA_INVALID_HANDLE) {
                    (void)process_handle_release(server, received[i]);
                }
            }
            if (caller) scheduler_thread_release(caller);
            fail_dispatched_call(port, &delivered, NEVA_STATUS_BAD_STATE);
            object_release(object);
            frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_STATE;
            return 0;
        }
        if (fault->request == PAGER_REQUEST_PAGE_IN
            || fault->request == PAGER_REQUEST_WRITEBACK) {
            fault->frame_handle = received[0];
        }
    }
    if (delivered.payload_paddr
        && ipc_window_map(server, delivered.payload_paddr,
                          delivered.payload_length) < 0) {
        for (uint32_t i = 0; i < NEVA_SERVICE_TRANSFER_MAX; i++) {
            if (received[i] != NEVA_INVALID_HANDLE) {
                (void)process_handle_release(server, received[i]);
            }
        }
        if (caller) scheduler_thread_release(caller);
        fail_dispatched_call(port, &delivered, NEVA_STATUS_NO_MEMORY);
        object_release(object);
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
        return 0;
    }
    int committed = 0;
    flags = spinlock_acquire_irqsave(&port->lock);
    if (binding == port->current_binding
        && binding->state == NEVA_SERVICE_BINDING_CURRENT) {
        for (uint32_t i = 0; i < port->inflight_limit; i++) {
            call = &port->calls[i];
            if (call->state != SERVICE_CALL_DISPATCHED
                || call->invocation_id != delivered.invocation_id) {
                continue;
            }
            server->service_binding = binding;
            server->service_invocation_id = delivered.invocation_id;
            server->service_pager_id = delivered.pager_delivery
                ? delivered.object_id : 0;
            for (uint32_t j = 0; j < NEVA_SERVICE_TRANSFER_MAX; j++) {
                if ((delivered.durable_transfer_mask & (1U << j)) != 0) {
                    server->service_durable_handles[j] = received[j];
                } else {
                    server->service_borrowed_handles[j] = received[j];
                }
            }
            committed = 1;
            break;
        }
    }
    spinlock_release(&port->lock);
    spinlock_irq_restore(flags);
    if (!committed) {
        ipc_window_unmap(server);
        for (uint32_t i = 0; i < NEVA_SERVICE_TRANSFER_MAX; i++) {
            if (received[i] != NEVA_INVALID_HANDLE) {
                (void)process_handle_release(server, received[i]);
            }
        }
        if (caller) scheduler_thread_release(caller);
        object_release(object);
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_CANCELLED;
        return 0;
    }
    if (caller) scheduler_thread_release(caller);
    frame->x[0] = NEVA_STATUS_OK;
    frame->x[1] = delivered.invocation_id;
    frame->x[2] = delivered.method;
    frame->x[3] = delivered.payload_length ? USER_IPCBUF_BASE : delivered.arg0;
    frame->x[4] = delivered.arg1;
    frame->x[5] = delivered.payload_length;
    frame->x[6] = received[0];
    frame->x[7] = delivered.caller_pid;
    frame->x[8] = received[1];
    frame->x[9] = delivered.interface_id;
    frame->x[10] = delivered.object_id;
    frame->x[11] = delivered.remote_object_type;
    object_release(object);
    return 0;
}

int service_syscall_reply(TrapFrame* frame, NevaThread* server) {
    if (!frame || !server || frame->x[0] > UINT32_MAX) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        return 0;
    }
    NevaObject* object = process_handle_acquire_typed(
        server, (neva_handle_t)frame->x[0], HANDLE_RIGHT_WRITE,
        NEVA_OBJECT_SERVICE_BINDING, NULL);
    if (!object) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
        return 0;
    }
    NevaServiceBinding* binding = (NevaServiceBinding*)object;
    NevaServicePort* port = binding->port;
    uint64_t invocation = frame->x[1];
    ServiceCall completed = { 0 };
    uint64_t flags = spinlock_acquire_irqsave(&port->lock);
    ServiceCall* call = NULL;
    for (uint32_t i = 0; i < port->inflight_limit; i++) {
        if (port->calls[i].state == SERVICE_CALL_DISPATCHED
            && port->calls[i].invocation_id == invocation) {
            call = &port->calls[i];
            break;
        }
    }
    if (!call || binding != port->current_binding
        || binding->state != NEVA_SERVICE_BINDING_CURRENT
        || binding->generation != call->binding_generation
        || server->service_binding != binding
        || server->service_invocation_id != invocation) {
        spinlock_release(&port->lock);
        spinlock_irq_restore(flags);
        object_release(object);
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_STALE;
        return 0;
    }
    completed = *call;
    call->state = SERVICE_CALL_REPLYING;
    port->inflight_calls--;
    spinlock_release(&port->lock);
    spinlock_irq_restore(flags);
    ipc_window_unmap(server);
    server->service_binding = NULL;
    server->service_invocation_id = 0;
    server->service_pager_id = 0;
    release_borrowed_handles(server);
    forget_durable_handles(server);

    NevaThread* caller = completed.pager_delivery
        ? NULL : scheduler_find_by_pid(completed.caller_pid);
    uint64_t reply_result = frame->x[2];
    if (caller && completed.payload_paddr && completed.payload_length
        && copy_to_user(caller->address_space,
                        completed.payload_user_vaddr,
                        physical_to_kernel(completed.payload_paddr),
                        completed.payload_length) < 0) {
        reply_result = (uint64_t)(int64_t)NEVA_STATUS_FAULT;
    }
    neva_handle_t reply_handle = NEVA_INVALID_HANDLE;
    if (caller && frame->x[3] != NEVA_INVALID_HANDLE
        && frame->x[3] <= UINT32_MAX) {
        reply_handle = process_handle_transfer(
            server, caller, (neva_handle_t)frame->x[3],
            HANDLE_RIGHT_KNOWN_MASK);
        if (reply_handle != NEVA_INVALID_HANDLE) {
            (void)process_handle_release(server, (neva_handle_t)frame->x[3]);
        }
    }
    int committed = 0;
    flags = spinlock_acquire_irqsave(&port->lock);
    for (uint32_t i = 0; i < port->inflight_limit; i++) {
        call = &port->calls[i];
        if (call->state != SERVICE_CALL_REPLYING
            || call->invocation_id != invocation) {
            continue;
        }
        if (completed.asynchronous) {
            call->state = SERVICE_CALL_COMPLETED;
            call->result = reply_result;
            call->reply_handle = reply_handle;
        } else {
            *call = (ServiceCall){ 0 };
        }
        committed = 1;
        break;
    }
    spinlock_release(&port->lock);
    spinlock_irq_restore(flags);
    if (!committed) {
        if (caller && reply_handle != NEVA_INVALID_HANDLE) {
            (void)process_handle_release(caller, reply_handle);
        }
        if (caller) scheduler_thread_release(caller);
        object_release(object);
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_CANCELLED;
        return 0;
    }
    if (completed.pager_delivery) {
        NevaStatus completion_status = (int64_t)reply_result <= 0
            ? (NevaStatus)(int64_t)reply_result
            : NEVA_STATUS_INVALID_ARGUMENT;
        notify_kernel_completion(&completed, completion_status, server);
        release_call_resources(port, &completed);
        object_release(&port->base);
    } else if (!completed.asynchronous) {
        release_call_resources(port, &completed);
        if (caller) {
            TrapFrame* caller_frame = (TrapFrame*)caller->kernel_sp;
            caller_frame->x[0] = reply_result;
            caller_frame->x[1] = reply_handle;
            scheduler_unblock(caller);
        }
        object_release(&port->base);
    } else if (caller && caller->state == THREAD_BLOCKED
               && caller->ipc_state == IPC_ASYNC_WAITING
               && (caller->ipc_wait_slot == 0xFF
                   || caller->ipc_wait_slot == completed.async_slot)) {
        TrapFrame* caller_frame = (TrapFrame*)caller->kernel_sp;
        caller_frame->x[0] = completed.async_slot;
        caller_frame->x[1] = reply_result;
        caller_frame->x[2] = reply_handle;
        caller->ipc_state = IPC_NONE;
        caller->ipc_wait_slot = 0xFF;
        flags = spinlock_acquire_irqsave(&port->lock);
        ServiceCall* ready = NULL;
        for (uint32_t i = 0; i < port->inflight_limit; i++) {
            if (port->calls[i].state == SERVICE_CALL_COMPLETED
                && port->calls[i].invocation_id == invocation) {
                ready = &port->calls[i];
                break;
            }
        }
        if (ready) *ready = (ServiceCall){ 0 };
        spinlock_release(&port->lock);
        spinlock_irq_restore(flags);
        if (ready) {
            release_call_resources(port, &completed);
            object_release(&port->base);
            scheduler_unblock(caller);
        }
    }
    if (caller) scheduler_thread_release(caller);
    object_release(object);
    frame->x[0] = NEVA_STATUS_OK;
    return 0;
}

int service_syscall_wait(TrapFrame* frame, NevaThread* caller) {
    if (!frame || !caller
        || (frame->x[0] != UINT64_MAX
            && frame->x[0] >= NEVA_SERVICE_CALLS_PER_PROCESS_MAX)
        || deadline_expired(frame->x[1])) {
        frame->x[0] = (uint64_t)(int64_t)(deadline_expired(frame->x[1])
            ? NEVA_STATUS_TIMED_OUT : NEVA_STATUS_INVALID_ARGUMENT);
        return 0;
    }
    uint8_t requested = frame->x[0] == UINT64_MAX ? 0xFF : (uint8_t)frame->x[0];
    uint64_t deadline = frame->x[1];
    if (deadline != 0) {
        caller->ipc_state = IPC_ASYNC_WAITING;
        caller->ipc_wait_slot = requested;
        scheduler_block_thread_until(caller, BLOCK_REASON_IPC_ASYNC, deadline);
    }
    NevaServicePort* ports[64] = { 0 };
    uint32_t port_count = 0;
    uint64_t registry_flags = spinlock_acquire_irqsave(&g_port_registry_lock);
    for (uint32_t i = 0; i < 64; i++) {
        if (g_ports[i]) ports[port_count++] =
            (NevaServicePort*)object_acquire(&g_ports[i]->base);
    }
    spinlock_release(&g_port_registry_lock);
    spinlock_irq_restore(registry_flags);
    for (uint32_t p = 0; p < port_count; p++) {
        NevaServicePort* port = ports[p];
        ServiceCall completed = { 0 };
        int found = 0;
        uint64_t flags = spinlock_acquire_irqsave(&port->lock);
        for (uint32_t i = 0; i < port->inflight_limit; i++) {
            ServiceCall* call = &port->calls[i];
            if (call->state == SERVICE_CALL_COMPLETED
                && call->caller_pid == caller->id
                && (requested == 0xFF || requested == call->async_slot)) {
                completed = *call;
                *call = (ServiceCall){ 0 };
                found = 1;
                break;
            }
        }
        spinlock_release(&port->lock);
        spinlock_irq_restore(flags);
        if (found) {
            scheduler_cancel_current_block(caller);
            caller->ipc_state = IPC_NONE;
            caller->ipc_wait_slot = 0xFF;
            release_call_resources(port, &completed);
            object_release(&port->base); // Call ownership.
            frame->x[0] = completed.async_slot;
            frame->x[1] = completed.result;
            frame->x[2] = completed.reply_handle;
            for (uint32_t j = p; j < port_count; j++) {
                object_release(&ports[j]->base);
            }
            return 0;
        }
        object_release(&port->base);
    }
    if (deadline == 0) {
        caller->ipc_state = IPC_NONE;
        caller->ipc_wait_slot = 0xFF;
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_WOULD_BLOCK;
        return 0;
    }
    return scheduler_commit_current_block(caller);
}

int service_wait_timed_out(NevaThread* caller, BlockReason reason) {
    if (!caller) return 0;
    if (reason == BLOCK_REASON_IPC_ASYNC) {
        caller->ipc_state = IPC_NONE;
        caller->ipc_wait_slot = 0xFF;
        return 1;
    }
    if (reason != BLOCK_REASON_IPC_CALL) return 0;

    NevaServicePort* ports[64] = { 0 };
    uint32_t port_count = 0;
    uint64_t registry_flags = spinlock_acquire_irqsave(&g_port_registry_lock);
    for (uint32_t i = 0; i < 64; i++) {
        if (g_ports[i]) {
            ports[port_count++] =
                (NevaServicePort*)object_acquire(&g_ports[i]->base);
        }
    }
    spinlock_release(&g_port_registry_lock);
    spinlock_irq_restore(registry_flags);

    int cancelled = 0;
    for (uint32_t p = 0; p < port_count; p++) {
        NevaServicePort* port = ports[p];
        ServiceCall timed_out = { 0 };
        uint32_t server_pid = 0;
        uint64_t flags = spinlock_acquire_irqsave(&port->lock);
        for (uint32_t i = 0; i < port->inflight_limit; i++) {
            ServiceCall* call = &port->calls[i];
            if (call->asynchronous || call->caller_pid != caller->id
                || (call->state != SERVICE_CALL_QUEUED
                    && call->state != SERVICE_CALL_DISPATCHED)) {
                continue;
            }
            timed_out = *call;
            if (call->state == SERVICE_CALL_QUEUED && port->queued_calls > 0) {
                port->queued_calls--;
            }
            if (call->state == SERVICE_CALL_DISPATCHED
                && port->inflight_calls > 0) {
                port->inflight_calls--;
                if (port->current_binding) {
                    server_pid = port->current_binding->owner_pid;
                }
            }
            *call = (ServiceCall){ 0 };
            cancelled = 1;
            break;
        }
        spinlock_release(&port->lock);
        spinlock_irq_restore(flags);
        if (server_pid) {
            NevaThread* server = scheduler_find_by_pid(server_pid);
            if (server && server->service_invocation_id
                              == timed_out.invocation_id) {
                ipc_window_unmap(server);
                abort_received_handles(server);
                server->service_binding = NULL;
                server->service_invocation_id = 0;
                server->service_pager_id = 0;
            }
            if (server) scheduler_thread_release(server);
        }
        if (timed_out.invocation_id) {
            release_call_resources(port, &timed_out);
            object_release(&port->base); // Call ownership.
        }
        object_release(&port->base); // Registry snapshot.
    }
    return cancelled;
}
