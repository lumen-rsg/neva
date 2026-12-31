#include "service/service_internal.h"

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

const INevaObjectVTable g_process_vtable = {
    .destroy = process_destroy,
    .get_type = NULL,
    .rpc = proc_object_rpc,
};

NevaProcessObject* proc_object_create(NevaThread* thread,
                                      NevaServiceDomain* domain,
                                      uint32_t initial_state) {
    NevaProcessObject* process = (NevaProcessObject*)kmalloc(sizeof(*process));
    NevaEvent* state_event = event_create(0, UINT64_MAX);
    if (!process || !state_event) {
        if (state_event) state_event->base.vtable->destroy(&state_event->base);
        if (process) kfree(process);
        return NULL;
    }
    object_init_typed(&process->base, &g_process_vtable, NEVA_OBJECT_PROCESS);
    object_acquire(&state_event->base);
    process->state_event = state_event;
    process->domain = (NevaServiceDomain*)object_acquire(&domain->base);
    process->thread = thread;
    process->process_id = thread->id;
    process->parent_process_id = 0;
    process->generation = service_next_nonzero(&g_next_process_generation);
    thread->service_process_id = process->process_id;
    thread->service_process_generation = process->generation;
    process->state = initial_state;
    process->last_transition = initial_state == NEVA_PROCESS_RUNNING
        ? NEVA_PROCESS_TRANSITION_RUNNING : NEVA_PROCESS_TRANSITION_CREATED;
    process->state_sequence = 1;
    NevaCredSnapshot cred = thread_cred_snapshot(thread);
    process->uid = cred.uid;
    process->gid = cred.gid;
    process->euid = cred.euid;
    process->egid = cred.egid;
    return process;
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
        && proc_state_live(process->state);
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

void service_process_exec_committed(NevaThread* thread) {
    if (!thread) return;
    if (thread->service_process) {
        NevaProcessObject* process = thread->service_process;
        uint64_t flags = spinlock_acquire_irqsave(&process->lock);
        process->exec_committed = 1;
        __atomic_fetch_add(&process->exec_generation, 1U, __ATOMIC_RELEASE);
        spinlock_release(&process->lock);
        spinlock_irq_restore(flags);
    }
    service_release_thread_async_slots(thread);
    service_cancel_calls(thread->id);
}

void service_process_sync_credentials_locked(NevaThread* owner) {
    if (!owner) return;
    if (owner->service_process) {
        NevaProcessObject* process = owner->service_process;
        uint64_t flags = spinlock_acquire_irqsave(&process->lock);
        process->uid = owner->uid;
        process->gid = owner->gid;
        process->euid = owner->euid;
        process->egid = owner->egid;
        spinlock_release(&process->lock);
        spinlock_irq_restore(flags);
    }
    // Caller holds owner->cred_lock, serializing against SYS_THREAD_CREATE.
    // Never skip if any sibling is live or unreaped, or if leader exited early.
    if (!__atomic_load_n(&owner->tg_leader_exited_early, __ATOMIC_ACQUIRE)
        && __atomic_load_n(&owner->tg_live_threads, __ATOMIC_ACQUIRE) <= 1U
        && __atomic_load_n(&owner->tg_unreaped_siblings, __ATOMIC_ACQUIRE)
               == 0U) {
        return;
    }
    for (int i = 0; i < NEVA_MAX_THREADS; i++) {
        NevaThread* sibling = scheduler_get_thread(i);
        if (!sibling) continue;
        if (sibling != owner && sibling->thread_group_leader == owner) {
            thread_cred_copy_locked(sibling, owner);
        }
        scheduler_thread_release(sibling);
    }
}

void service_process_sync_credentials(NevaThread* thread) {
    NevaThread* owner = thread_process_leader(thread);
    if (!owner) return;
    uint64_t cred_irq = thread_cred_lock(owner);
    service_process_sync_credentials_locked(owner);
    thread_cred_unlock(owner, cred_irq);
}

void service_process_stopped(NevaThread* thread, int exit_status) {
    if (!thread || !thread->service_process) return;
    device_resource_domain_stopped((NevaObject*)thread->service_domain);
    NevaProcessObject* process = thread->service_process;
    uint64_t flags = spinlock_acquire_irqsave(&process->lock);
    if (process->state != NEVA_PROCESS_EXITED) {
        process->state = NEVA_PROCESS_EXITED;
        if (process->job_group) {
            proc_job_mark_orphan_dirty(process->job_group->job_control);
        }
        process->last_transition = NEVA_PROCESS_TRANSITION_EXITED;
        process->state_sequence++;
        if (process->state_sequence == 0) process->state_sequence = 1;
        process->exit_status = exit_status;
        process->thread = NULL;
    }
    spinlock_release(&process->lock);
    spinlock_irq_restore(flags);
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
    if (!thread) return;
    service_release_thread_async_slots(thread);
    if (!thread->service_process || !thread->service_domain) {
        service_cancel_calls(thread->id);
        return;
    }
    NevaProcessObject* process = thread->service_process;
    int bootstrap_init_died = process == g_bootstrap_init_process;
    device_resource_domain_released((NevaObject*)thread->service_domain);
    service_cancel_calls(thread->id);
    proc_job_control_detach_exit(process);
    process_notify_exit(process);
    proc_domain_release_reservation(thread->service_domain,
                                    &process->reserved_quota,
                                    process->reserved_handles, thread->id);
    thread->service_process = NULL;
    thread->service_domain = NULL;
    object_release(&process->base);
    if (bootstrap_init_died) {
        g_bootstrap_init_process = NULL;
        LOG_ERROR0("INIT_DEATH_RECOVERY: ENTER\n");
        if (g_init_recovery_handler) g_init_recovery_handler();
    }
}
