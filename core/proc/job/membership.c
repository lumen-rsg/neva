#include "service/service_internal.h"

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

NevaStatus proc_group_attach_locked(NevaJobControl* job,
                                    NevaProcessGroup* group,
                                    NevaProcessObject* process,
                                    uint32_t process_flags) {
    uint64_t process_irq = spinlock_acquire_irqsave(&process->lock);
    NevaStatus status = NEVA_STATUS_OK;
    if (job->terminating || group->retired || group->job_control != job
        || !proc_state_live(process->state)) {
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
        proc_job_mark_orphan_dirty(job);
        if (process->thread) {
            process->thread->service_process_group_id = group->process_group_id;
            process->thread->service_process_group_generation = group->generation;
        }
    }
    spinlock_release(&process->lock);
    spinlock_irq_restore(process_irq);
    return status;
}

uint64_t proc_job_create_group(NevaJobControl* job,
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
    object_init_typed(&group->base, &g_process_group_vtable,
                      NEVA_OBJECT_PROCESS_GROUP);
    object_acquire(&event->base);
    group->state_event = event;
    group->job_control = job;
    object_acquire(&job->base); // Group lifecycle ownership.
    group->job_control_id = job->job_control_id;
    group->session_id = create.session_id;
    group->process_group_id = service_next_nonzero(&g_next_process_group_id);
    group->generation = service_next_nonzero(&g_next_process_group_generation);
    group->state_sequence = 1;
    group->leader_process_id = leader->process_id;
    group->leader_process_generation = leader->generation;

    object_acquire(&group->base);  // Local transaction pin across publish.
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
        status = proc_group_attach_locked(job, group, leader, leader_flags);
        if (status == NEVA_STATUS_OK) {
            job->groups[job->group_count++] = group;
        }
    }
    spinlock_release(&job->lock);
    spinlock_irq_restore(flags);
    if (status != NEVA_STATUS_OK) {
        object_release(object);
        object_release(&leader->base);
        object_release(&group->base);
        object_release(&group->base);
        object_release(&group->base);
        return (uint64_t)(int64_t)status;
    }

    neva_handle_t handle = process_handle_register(
        message->caller, &group->base,
        HANDLE_RIGHT_RPC | HANDLE_RIGHT_ADMIN | HANDLE_RIGHT_INSPECT
            | HANDLE_RIGHT_SIGNAL | HANDLE_RIGHT_TRANSFER);
    if (handle == NEVA_INVALID_HANDLE) {
        proc_job_control_detach_exit(leader);
        object_release(object);
        object_release(&group->base);
        return (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
    }
    object_release(object);
    proc_job_refresh_orphans(job);
    (void)event_signal(group->state_event, 1);
    object_release(&group->base); // Release local transaction pin.
    return handle;
}

uint64_t proc_job_change_member(NevaJobControl* job,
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
        status = proc_group_attach_locked(job, group, process, 0);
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
                proc_job_mark_orphan_dirty(job);
                release_process = process;
                release_group = group;
                if (group->member_count == 0) {
                    proc_group_remove_from_job_locked(job, group);
                    release_registry = group;
                }
            }
        }
        spinlock_release(&process->lock);
        spinlock_irq_restore(process_irq);
    }
    spinlock_release(&job->lock);
    spinlock_irq_restore(flags);
    proc_job_refresh_orphans(job);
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

void proc_job_control_detach_exit(NevaProcessObject* process) {
    if (!process) return;
    NevaProcessGroup* group = proc_group_pin(process);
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
                proc_group_remove_from_job_locked(job, group);
                release_registry = group;
            }
        }
    }
    spinlock_release(&process->lock);
    spinlock_irq_restore(process_flags);
    spinlock_release(&job->lock);
    spinlock_irq_restore(flags);
    proc_job_refresh_orphans(job);
    if (detached) {
        (void)event_signal(group->state_event, 1);
        object_release(&process->base); // Group membership ownership.
        object_release(&group->base);   // Process membership ownership.
    }
    object_release(&group->base); // Inspection pin.
    if (release_registry) object_release(&release_registry->base);
}
