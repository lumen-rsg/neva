#include "service/service_internal.h"

static uint64_t process_group_rpc(NevaObject* object,
                                  const NevaMessage* message);

// Normalize a member PID/TID argument to its thread-group leader TGID before
// acquiring job->lock (preserves strict lock hierarchy: never call scheduler
// lookups under job->lock).
static uint32_t normalize_member_tgid(uint32_t pid) {
    if (pid == 0U) return 0U;
    NevaThread* thread = scheduler_find_by_pid(pid);
    if (!thread) return pid;
    uint32_t tgid = thread_process_leader(thread)->id;
    scheduler_thread_release(thread);
    return tgid;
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

const INevaObjectVTable g_process_group_vtable = {
    .destroy = process_group_destroy,
    .get_type = NULL,
    .rpc = process_group_rpc,
};

static uint64_t process_group_rpc(NevaObject* object,
                                  const NevaMessage* message) {
    NevaProcessGroup* group = (NevaProcessGroup*)object;
    if (!message || !message->caller) {
        return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaJobControl* job = group->job_control;
    proc_job_refresh_orphans(job);
    if (message->method == PROCESS_GROUP_RPC_DUP_SESSION_LEADER
        || message->method == PROCESS_GROUP_RPC_DUP_MEMBER_PROCESS) {
        int leader = message->method == PROCESS_GROUP_RPC_DUP_SESSION_LEADER;
        if (message->arg1 || message->arg2 || message->arg0 > UINT32_MAX
            || (leader ? message->arg0 != 0 : message->arg0 == 0)) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaProcessObject* selected = NULL;
        uint32_t pid = leader
            ? group->session_leader_process_id
            : normalize_member_tgid((uint32_t)message->arg0);
        uint64_t flags = spinlock_acquire_irqsave(&job->lock);
        if (leader) pid = group->session_leader_process_id;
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
        uint32_t member_tgid = normalize_member_tgid((uint32_t)message->arg0);
        uint64_t flags = spinlock_acquire_irqsave(&job->lock);
        NevaStatus status = group->retired
                || group->generation != (uint32_t)message->arg1
            ? NEVA_STATUS_STALE : NEVA_STATUS_NOT_FOUND;
        if (status == NEVA_STATUS_NOT_FOUND) {
            for (uint32_t i = 0; i < group->member_count; i++) {
                if (group->members[i]->process_id == member_tgid) {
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
    if (signal_if_member) {
        member_pid = normalize_member_tgid(member_pid);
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
