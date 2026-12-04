#include "service/service_internal.h"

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
    NevaProcessObject* process = proc_object_create(
        child, domain, start_suspended
            ? NEVA_PROCESS_SUSPENDED : NEVA_PROCESS_RUNNING);
    if (!process) return NEVA_STATUS_NO_MEMORY;
    object_acquire(&process->base); // Unpublished fork transaction ownership.
    process->parent_process_id = parent->id;

    VmQuota zero_quota = { 0 };
    NevaStatus status = proc_domain_reserve_process(domain, &zero_quota, 0);
    if (status != NEVA_STATUS_OK) {
        object_release(&process->base);
        return status;
    }
    int domain_published = 0;
    if (proc_domain_publish_member(domain, child->id) < 0) {
        proc_domain_release_reservation(domain, &zero_quota, 0, child->id);
        object_release(&process->base);
        return NEVA_STATUS_BAD_STATE;
    }
    domain_published = 1;

    NevaProcessGroup* group = proc_group_pin(parent_process);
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
        status = stable ? proc_group_attach_locked(job, group, process, 0)
                        : NEVA_STATUS_STALE;
        spinlock_release(&job->lock);
        spinlock_irq_restore(flags);
        object_release(&group->base); // Inspection pin.
        if (status != NEVA_STATUS_OK) {
            object_release(&process->base);
            object_release(&group->base);
            proc_domain_release_reservation(domain, &zero_quota, 0, child->id);
            object_release(&process->base);
            return status;
        }
        attached = 1;
    }

    status = process_handle_commit_fork(
        parent, child, child->intrinsic_process_handle,
        &parent_process->base, &process->base, parent_process_handle);
    if (status != NEVA_STATUS_OK) {
        if (attached) proc_job_control_detach_exit(process);
        if (domain_published) {
            proc_domain_release_reservation(domain, &zero_quota, 0, child->id);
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
    proc_job_control_detach_exit(process);
    VmQuota zero_quota = { 0 };
    proc_domain_release_reservation(domain, &zero_quota, 0, child->id);
    child->service_process = NULL;
    child->service_domain = NULL;
    object_release(&process->base);
    if (parent && parent_process_handle) {
        (void)process_handle_release(parent, parent_process_handle);
    }
}
