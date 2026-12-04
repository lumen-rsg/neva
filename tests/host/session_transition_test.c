// Exercise the real allocation-free membership commit, including refusal
// before publication. Section GC removes unrelated service runtime code.
#include "../../core/proc/group/move.c"
#include "../../core/proc/job/orphans.c"
#include "../../core/proc/process/object.c"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

[[noreturn]] void panic_assert(const char* expression, const char* file,
                               uint32_t line, const char* message) {
    fprintf(stderr, "%s:%u: %s: %s\n", file, line, expression, message);
    abort();
}

static NevaJobControl g_job;
static NevaProcessGroup g_old, g_other, g_prepared;
static NevaProcessObject g_parent, g_child, g_peer;
static NevaThread g_caller, g_child_thread;

uint64_t spinlock_acquire_irqsave(SpinLock* lock) {
    assert(lock->lock == 0);
    lock->lock = 1;
    return 0;
}
void spinlock_release(SpinLock* lock) { assert(lock->lock == 1); lock->lock = 0; }
void spinlock_irq_restore(uint64_t flags) { (void)flags; }
NevaObject* object_acquire(NevaObject* object) { object->ref_count++; return object; }

static void setup(void) {
    memset(&g_job, 0, sizeof(g_job));
    memset(&g_old, 0, sizeof(g_old));
    memset(&g_other, 0, sizeof(g_other));
    memset(&g_prepared, 0, sizeof(g_prepared));
    memset(&g_parent, 0, sizeof(g_parent));
    memset(&g_child, 0, sizeof(g_child));
    memset(&g_peer, 0, sizeof(g_peer));
    memset(&g_caller, 0, sizeof(g_caller));
    memset(&g_child_thread, 0, sizeof(g_child_thread));
    g_job.max_groups = 3; g_job.max_members = 4;
    g_job.group_count = 1; g_job.member_count = 2; g_job.groups[0] = &g_old;
    g_old.job_control = &g_job; g_old.session_id = 100; g_old.process_group_id = 7;
    g_old.generation = 1; g_old.leader_process_id = 10; g_old.session_leader_process_id = 10;
    g_old.member_count = 2; g_old.members[0] = &g_parent; g_old.members[1] = &g_child;
    g_parent.process_id = 10; g_parent.session_id = 100; g_parent.job_group = &g_old;
    g_child.process_id = 11; g_child.parent_process_id = 10; g_child.session_id = 100;
    g_child.job_group = &g_old; g_child.thread = &g_child_thread;
    g_child.state = NEVA_PROCESS_RUNNING; g_child.job_flags = NEVA_PROCESS_JOB_FLAG_ATTACHED;
    g_caller.id = 11; g_caller.service_process = &g_child;
    g_prepared.job_control = &g_job; g_prepared.process_group_id = 8;
    g_prepared.generation = 2; g_prepared.leader_process_id = 11;
}

static NevaStatus move(uint32_t pgid, int session, NevaProcessGroup* prepared) {
    NevaProcessGroup *old = NULL, *target = NULL, *retired = NULL;
    NevaStatus status = process_group_move_locked(&g_job, &g_child, &g_caller,
                                                 pgid, session, prepared,
                                                 &old, &target, &retired);
    if (status != NEVA_STATUS_OK) {
        assert(!old && !target && !retired);
        assert(g_child.job_group == &g_old && g_child.session_id == 100);
        assert(g_old.member_count == 2 && g_job.member_count == 2);
    }
    return status;
}

int main(void) {
    setup();
    assert(move(10, 0, NULL) == NEVA_STATUS_OK); // Allocation-free no-op.
    assert(move(11, 0, NULL) == NEVA_STATUS_NO_MEMORY);
    assert(move(99, 0, &g_prepared) == NEVA_STATUS_ACCESS_DENIED);
    g_job.max_groups = 1;
    assert(move(11, 0, &g_prepared) == NEVA_STATUS_LIMIT_REACHED);
    setup();
    g_child.job_flags |= NEVA_PROCESS_JOB_FLAG_SESSION_LEADER;
    assert(move(11, 0, &g_prepared) == NEVA_STATUS_ACCESS_DENIED);
    assert(move(11, 1, &g_prepared) == NEVA_STATUS_ACCESS_DENIED);
    setup();
    g_caller.id = 10; g_caller.service_process = &g_parent;
    g_child.exec_committed = 1;
    assert(move(11, 0, &g_prepared) == NEVA_STATUS_BUSY);
    g_child.exec_committed = 0; g_parent.session_id = 200;
    assert(move(11, 0, &g_prepared) == NEVA_STATUS_ACCESS_DENIED);
    g_parent.session_id = 100; g_child.parent_process_id = 12;
    assert(move(11, 0, &g_prepared) == NEVA_STATUS_ACCESS_DENIED);
    g_child.parent_process_id = 10;
    assert(move(11, 1, &g_prepared) == NEVA_STATUS_ACCESS_DENIED);
    assert(move(11, 0, &g_prepared) == NEVA_STATUS_OK);
    assert(g_child.job_group == &g_prepared && g_child.session_id == 100);
    assert(g_prepared.session_leader_process_id == 10 && g_prepared.member_count == 1);
    assert(g_job.group_count == 2 && g_job.member_count == 2 && g_old.member_count == 1);
    assert(g_child_thread.service_process_group_id == 8);

    setup();
    assert(move(11, 1, &g_prepared) == NEVA_STATUS_OK);
    assert(g_child.session_id != 100 && g_child.session_id == g_prepared.session_id);
    assert(g_child.established_session_id == g_child.session_id);
    assert(g_prepared.session_leader_process_id == 11);
    assert(g_child.job_flags == (NEVA_PROCESS_JOB_FLAG_ATTACHED
        | NEVA_PROCESS_JOB_FLAG_GROUP_LEADER | NEVA_PROCESS_JOB_FLAG_SESSION_LEADER));
    assert(g_old.member_count == 1 && g_job.member_count == 2);

    setup();
    // A PID remains a process-group ID even after its original leader moves.
    g_other.job_control = &g_job; g_other.session_id = 100;
    g_other.leader_process_id = 11; g_other.member_count = 1;
    g_other.members[0] = &g_peer; g_job.groups[g_job.group_count++] = &g_other;
    assert(move(11, 1, &g_prepared) == NEVA_STATUS_ACCESS_DENIED);
    g_other.session_id = 200;
    assert(move(11, 0, &g_prepared) == NEVA_STATUS_ACCESS_DENIED);

    setup();
    // At the group limit, replacing a sole-member old group is still admitted.
    g_old.members[0] = &g_child; g_old.member_count = 1;
    g_job.member_count = 1; g_job.max_groups = 1;
    NevaProcessGroup *old = NULL, *target = NULL, *retired = NULL;
    assert(process_group_move_locked(&g_job, &g_child, &g_caller, 11, 1, &g_prepared,
        &old, &target, &retired) == NEVA_STATUS_OK);
    assert(old == &g_old && target == &g_prepared && retired == &g_old);
    assert(g_old.retired && !g_old.member_count && g_job.group_count == 1);
    uint32_t selector_type, selector_generation;
    uint64_t selector_id;
    g_old.base.type = NEVA_OBJECT_PROCESS_GROUP;
    assert(service_wait_selector_identity(&g_old.base, &selector_type, &selector_id,
        &selector_generation) == NEVA_STATUS_OK);
    assert(selector_type == NEVA_OBJECT_PROCESS_GROUP && selector_id == 7 && selector_generation == 1);
    assert(g_job.groups[0] == &g_prepared && g_job.member_count == 1);
    setup();
    g_parent.state = NEVA_PROCESS_RUNNING;
    assert(move(11, 0, &g_prepared) == NEVA_STATUS_OK);
    OrphanNotice notice = { 0 };
    job_collect_orphans_locked(&g_job, &notice);
    assert(!notice.count && !(g_prepared.flags & NEVA_PROCESS_GROUP_FLAG_ORPHANED));
    assert(g_old.flags & NEVA_PROCESS_GROUP_FLAG_ORPHANED);
    g_child.state = NEVA_PROCESS_STOPPED;
    g_parent.state = NEVA_PROCESS_EXITED;
    job_collect_orphans_locked(&g_job, &notice);
    assert(notice.count == 1 && notice.members[0] == &g_child);
    assert(g_child_thread.service_group_orphaned);
    notice.count = 0;
    job_collect_orphans_locked(&g_job, &notice);
    assert(!notice.count); // Exactly one notification per orphan transition.
    g_parent.state = NEVA_PROCESS_RUNNING;
    job_collect_orphans_locked(&g_job, &notice);
    assert(!g_child_thread.service_group_orphaned);
    g_old.session_id = 200;
    job_collect_orphans_locked(&g_job, &notice);
    assert(notice.count == 1 && g_child_thread.service_group_orphaned);
    puts("Session/group transactional admission and orphan parent graph: PASS");
    return 0;
}
