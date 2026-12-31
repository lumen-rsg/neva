#include "service/service_internal.h"

// Isolate on a full 64-byte cacheline so adjacent translation units' hot locks
// (such as capability_lock) cannot be packed into bytes [+4..+63].
_Alignas(64) uint32_t g_job_orphan_dirty_count = 0;
uint8_t g_job_orphan_dirty_cacheline_pad[56] = { 0 };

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
                int live = proc_state_live(parent->state);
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
    proc_job_clear_orphan_dirty(job);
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

void proc_job_refresh_orphans(NevaJobControl* job) {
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

void service_process_refresh_job_control(NevaThread* thread) {
    if (__atomic_load_n(&g_job_orphan_dirty_count, __ATOMIC_ACQUIRE) == 0U) {
        return;
    }
    if (!thread || !thread->service_process) return;
    NevaProcessGroup* group = proc_group_pin(thread->service_process);
    if (!group) return;
    proc_job_refresh_orphans(group->job_control);
    object_release(&group->base);
}
