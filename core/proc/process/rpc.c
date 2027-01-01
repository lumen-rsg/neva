#include "service/service_internal.h"

uint64_t proc_object_rpc(NevaObject* object, const NevaMessage* message) {
    NevaProcessObject* process = (NevaProcessObject*)object;
    if (!message || !message->caller) return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
    if (message->method == PROCESS_RPC_SETSID || message->method == PROCESS_RPC_SETPGID) {
        return proc_change_group(process, message, message->method == PROCESS_RPC_SETSID);
    }
    if (message->method == PROCESS_RPC_GETSID || message->method == PROCESS_RPC_GETPGID
        || message->method == PROCESS_RPC_DUP_GROUP) {
        if (message->arg0 > UINT32_MAX || message->arg1 || message->arg2) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        uint32_t caller_tgid = thread_process_leader(message->caller)->id;
        if (message->arg0 && caller_tgid != process->process_id) {
            return (uint64_t)(int64_t)NEVA_STATUS_ACCESS_DENIED;
        }
        if (message->arg0 && message->method != PROCESS_RPC_DUP_GROUP) {
            // Discovery is authorized by the caller's own Process capability
            // and the same credential policy as System process inspection.
            NevaThread* target = scheduler_find_by_pid((uint32_t)message->arg0);
            if (!target) return (uint64_t)(int64_t)NEVA_STATUS_NOT_FOUND;
            NevaThread* target_leader = thread_process_leader(target);
            uint64_t result = (uint64_t)(int64_t)NEVA_STATUS_ACCESS_DENIED;
            if (process_may_inspect(message->caller, target)) {
                NevaProcessGroup* peer = target_leader->service_process
                    ? proc_group_pin(target_leader->service_process) : NULL;
                result = peer ? message->method == PROCESS_RPC_GETSID
                    ? peer->session_leader_process_id : peer->leader_process_id
                    : (uint64_t)(int64_t)NEVA_STATUS_NOT_FOUND;
                if (peer) object_release(&peer->base);
            }
            scheduler_thread_release(target);
            return result;
        }
        NevaProcessGroup* group = proc_group_pin(process);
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
            result = (caller_tgid == process->process_id
                || caller_tgid == process->parent_process_id)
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
        if (!target || target->service_process_generation != process->generation) {
            if (target) scheduler_thread_release(target);
            return (uint64_t)(int64_t)NEVA_STATUS_BAD_STATE;
        }
        int result = scheduler_signal_thread(target, (int)message->arg0);
        scheduler_thread_release(target);
        return result == 0 ? NEVA_STATUS_OK
            : (uint64_t)(int64_t)(result <= NEVA_STATUS_INVALID_ARGUMENT
                                  && result >= NEVA_STATUS_LIMIT_REACHED
                                      ? result : NEVA_STATUS_BAD_STATE);
    }
    if (message->method == PROCESS_RPC_TERMINATE) {
        NevaThread* target = scheduler_find_by_pid(process->process_id);
        if (!target || target->service_process_generation != process->generation) {
            if (target) scheduler_thread_release(target);
            return (uint64_t)(int64_t)NEVA_STATUS_BAD_STATE;
        }
        int result = scheduler_request_kill(process->process_id,
                                            (int)message->arg0);
        scheduler_thread_release(target);
        return result == 0 ? NEVA_STATUS_OK
            : (uint64_t)(int64_t)NEVA_STATUS_BAD_STATE;
    }
    if (message->method == PROCESS_RPC_DUP_EXIT_EVENT) {
        NevaEvent* event = event_create(0, 1);
        if (!event) return (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
        object_acquire(&event->base); // Local pin across registration.
        uint64_t flags = spinlock_acquire_irqsave(&process->lock);
        int terminal = process->state == NEVA_PROCESS_EXITED;
        int admitted = terminal
            || process->exit_waiter_count < PROCESS_EXIT_WAITER_MAX;
        if (admitted && !terminal) {
            object_acquire(&event->base); // Process waiter array ownership.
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
            int removed = 0;
            if (!terminal) {
                flags = spinlock_acquire_irqsave(&process->lock);
                for (uint32_t i = 0; i < process->exit_waiter_count; i++) {
                    if (process->exit_waiters[i] != event) continue;
                    process->exit_waiters[i] = process->exit_waiters[
                        --process->exit_waiter_count];
                    process->exit_waiters[process->exit_waiter_count] = NULL;
                    removed = 1;
                    break;
                }
                spinlock_release(&process->lock);
                spinlock_irq_restore(flags);
            }
            if (removed) object_release(&event->base);
            object_release(&event->base); // Local pin.
            return (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
        }
        if (terminal) (void)event_signal(event, 1);
        object_release(&event->base); // Local pin.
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
        NevaThread* target = scheduler_find_by_pid(process->process_id);
        if (!target || target->service_process_generation != process->generation) {
            if (target) scheduler_thread_release(target);
            return (uint64_t)(int64_t)NEVA_STATUS_BAD_STATE;
        }
        int resumed = scheduler_resume_thread(process->process_id);
        scheduler_thread_release(target);
        if (resumed < 0) {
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
