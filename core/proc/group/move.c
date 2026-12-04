#include "service/service_internal.h"

uint32_t g_next_session_identity = 1;

// A membership may now move while another CPU inspects it. Pin under the
// Process lock; the group keeps its JobControl alive until the pin is released.
NevaProcessGroup* proc_group_pin(NevaProcessObject* process) {
    uint64_t flags = spinlock_acquire_irqsave(&process->lock);
    NevaProcessGroup* group = process->job_group;
    if (group) object_acquire(&group->base);
    spinlock_release(&process->lock);
    spinlock_irq_restore(flags);
    return group;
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
    object_init_typed(&group->base, &g_process_group_vtable, NEVA_OBJECT_PROCESS_GROUP);
    object_acquire(&group->base); // Unpublished transaction ownership.
    object_acquire(&event->base);
    object_acquire(&job->base);
    group->state_event = event;
    group->job_control = job;
    group->job_control_id = job->job_control_id;
    group->process_group_id = service_next_nonzero(&g_next_process_group_id);
    group->generation = service_next_nonzero(&g_next_process_group_generation);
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
        || !proc_state_live(process->state)) return NEVA_STATUS_NOT_FOUND;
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
            ? (1ULL << 63) | service_next_nonzero(&g_next_session_identity) : old->session_id;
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
        proc_group_remove_from_job_locked(job, old);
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

uint64_t proc_change_group(NevaProcessObject* process, const NevaMessage* message,
                           int new_session) {
    if (message->arg0 > INT32_MAX || message->arg1 || message->arg2
        || (new_session && message->arg0)) return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
    NevaProcessGroup* pinned = proc_group_pin(process);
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
    proc_job_refresh_orphans(job);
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
