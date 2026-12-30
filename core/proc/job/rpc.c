#include "service/service_internal.h"

static uint64_t job_control_rpc(NevaObject* object, const NevaMessage* message);

static void job_control_destroy(NevaObject* object) {
    NevaJobControl* job = (NevaJobControl*)object;
    uint64_t flags = spinlock_acquire_irqsave(&job->lock);
    job->terminating = 1;
    proc_job_clear_orphan_dirty(job);
    KASSERT(job->group_count == 0 && job->member_count == 0,
            "JobControl destroyed with live membership");
    NevaServicePort* manager_port = job->manager_port;
    job->manager_port = NULL;
    spinlock_release(&job->lock);
    spinlock_irq_restore(flags);
    if (manager_port) object_release(&manager_port->base);
    kfree(job);
}

const INevaObjectVTable g_job_control_vtable = {
    .destroy = job_control_destroy,
    .get_type = NULL,
    .rpc = job_control_rpc,
};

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

uint64_t proc_factory_create_job_control(const NevaMessage* message) {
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
    object_init_typed(&job->base, &g_job_control_vtable,
                      NEVA_OBJECT_JOB_CONTROL);
    job->job_control_id = service_next_nonzero(&g_next_job_control_id);
    job->generation = service_next_nonzero(&g_next_job_control_generation);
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
        return proc_job_create_group(job, message);
    }
    if (message->method == JOB_CONTROL_RPC_JOIN) {
        return proc_job_change_member(job, message, 1);
    }
    if (message->method == JOB_CONTROL_RPC_LEAVE) {
        return proc_job_change_member(job, message, 0);
    }
    if (message->method == JOB_CONTROL_RPC_ENUMERATE) {
        return job_control_enumerate(job, message);
    }
    if (message->method == JOB_CONTROL_RPC_REGISTER_MANAGER_PORT) {
        if (message->arg0 == 0 || message->arg0 > UINT32_MAX
            || message->arg1 == 0 || message->arg2 != 0) {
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
        if (message->arg0 == 0 || message->arg0 > UINT32_MAX
            || message->arg1 == 0 || message->arg1 > UINT32_MAX
            || message->arg2 != 0) {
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
