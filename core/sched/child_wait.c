#include "sched_internal.h"
#include "debug.h"
#include "service_runtime.h"
#include "timekeeping.h"

typedef struct ChildWaitQuery {
    uint32_t selector_type;
    uint64_t selector_id;
    uint32_t selector_generation;
    uint32_t options;
} ChildWaitQuery;

typedef struct {
    NevaThread* child;
    uint32_t report_index;
    uint64_t order;
    uint8_t exit_report;
} SelectedChildReport;

typedef enum ChildWaitOutcome {
    CHILD_WAIT_DYING,
    CHILD_WAIT_EXITED,
    CHILD_WAIT_NONTERMINAL,
    CHILD_WAIT_NO_CHILD,
    CHILD_WAIT_WOULD_BLOCK,
    CHILD_WAIT_INTERRUPTED,
    CHILD_WAIT_TIMED_OUT,
    CHILD_WAIT_BUSY,
    CHILD_WAIT_BLOCK,
} ChildWaitOutcome;

static ChildWaitQuery child_wait_query_from_thread(const NevaThread* parent) {
    return (ChildWaitQuery){
        .selector_type = parent->wait.child_selector_type,
        .selector_id = parent->wait.child_selector_id,
        .selector_generation = parent->wait.child_selector_generation,
        .options = parent->wait.child_options,
    };
}

static uint32_t thread_process_id_locked(const NevaThread* thread) {
    if (!thread) return 0;
    const NevaThread* leader = thread->thread_group_leader
        ? thread->thread_group_leader : thread;
    return leader->id;
}

static int child_selected_locked(const NevaThread* parent,
                                 const NevaThread* child,
                                 const ChildWaitQuery* query) {
    if (!parent || !child || !query
        || child->parent_pid != thread_process_id_locked(parent)) {
        return 0;
    }
    if (query->selector_type == 0) {
        return query->selector_id == 0 || query->selector_id == child->id;
    }
    return service_process_wait_matches(
        child, query->selector_type, query->selector_id,
        query->selector_generation);
}

static int report_kind_requested(uint32_t options, uint32_t kind) {
    if (kind == WAIT_KIND_STOPPED) return (options & WAIT_REPORT_STOPPED) != 0;
    if (kind == WAIT_KIND_CONTINUED) {
        return (options & WAIT_REPORT_CONTINUED) != 0;
    }
    return kind == WAIT_KIND_EXITED && (options & WAIT_REPORT_EXITED) != 0;
}

static int find_child_report_locked(NevaThread* parent,
                                    const ChildWaitQuery* query,
                                    SelectedChildReport* selected,
                                    int* matching_children) {
    if (selected) *selected = (SelectedChildReport){ 0 };
    if (matching_children) *matching_children = 0;
    for (int i = 0; i < g_sched_thread_count; i++) {
        NevaThread* child = g_sched_threads[i];
        if (!child_selected_locked(parent, child, query)) {
            continue;
        }
        if (matching_children) *matching_children = 1;
        for (uint32_t report = 0; report < child->child_report_count; report++) {
            uint32_t slot = (child->child_report_head + report)
                % (NEVA_PROCESS_REPORT_MAX + 1U);
            ChildStateReport* candidate = &child->child_reports[slot];
            if (!report_kind_requested(query->options, candidate->kind)) continue;
            if (!selected || !selected->child
                || candidate->order < selected->order) {
                *selected = (SelectedChildReport){
                    .child = child,
                    .report_index = report,
                    .order = candidate->order,
                };
            }
            break;
        }
        if (child->state == THREAD_ZOMBIE && child->resources_released
            && report_kind_requested(query->options, WAIT_KIND_EXITED)
            && (!selected || !selected->child
                || child->wait_sequence < selected->order)) {
            *selected = (SelectedChildReport){
                .child = child,
                .order = child->wait_sequence,
                .exit_report = 1,
            };
        }
    }
    return selected && selected->child;
}

static void consume_nonterminal_report_locked(NevaThread* parent,
                                              NevaThread* child,
                                              uint32_t report_index,
                                              int make_runnable) {
    uint32_t slot = (child->child_report_head + report_index)
        % (NEVA_PROCESS_REPORT_MAX + 1U);
    ChildStateReport report = child->child_reports[slot];
    TrapFrame* frame = (TrapFrame*)parent->kernel_sp;
    if (frame) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_OK;
        frame->x[1] = child->id;
        frame->x[2] = (uint64_t)(int64_t)report.status;
        frame->x[3] = report.kind;
        frame->x[4] = 0;
    }
    for (uint32_t index = report_index + 1U;
         index < child->child_report_count; index++) {
        uint32_t from = (child->child_report_head + index)
            % (NEVA_PROCESS_REPORT_MAX + 1U);
        uint32_t to = (child->child_report_head + index - 1U)
            % (NEVA_PROCESS_REPORT_MAX + 1U);
        child->child_reports[to] = child->child_reports[from];
    }
    child->child_report_count--;
    sched_deadline_unlink_locked(parent);
    sched_wait_reset_locked(parent);
    if (make_runnable) sched_make_runnable_locked(parent);
}

static void consume_child_report_locked(NevaThread* parent,
                                        NevaThread* child,
                                        int make_runnable) {
    TrapFrame* frame = (TrapFrame*)parent->kernel_sp;
    if (frame) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_OK;
        frame->x[1] = child->id;
        frame->x[2] = (uint64_t)(int64_t)child->exit_code;
        frame->x[3] = WAIT_KIND_EXITED;
        frame->x[4] = child->exit_signal;
    }
    sched_deadline_unlink_locked(parent);
    sched_wait_reset_locked(parent);
    if (make_runnable) sched_make_runnable_locked(parent);
    child->parent_pid = 0;
    child->state = THREAD_REAPABLE;
    child->reap_requested = 1;
}

void sched_complete_parent_wait_locked(NevaThread* child,
                                       DeferredWaitCompletion* completion) {
    if (!child || !completion || completion->parent
        || !child->resources_released || child->parent_pid == 0
        || child->state != THREAD_ZOMBIE) {
        return;
    }
    for (int i = 0; i < g_sched_thread_count; i++) {
        NevaThread* parent = g_sched_threads[i];
        if (!parent || thread_process_id_locked(parent) != child->parent_pid
            || parent->state != THREAD_BLOCKED
            || parent->wait.reason != BLOCK_REASON_CHILD) {
            continue;
        }
        ChildWaitQuery query = child_wait_query_from_thread(parent);
        SelectedChildReport selected;
        int matching = 0;
        if (!find_child_report_locked(parent, &query, &selected, &matching)
            || !selected.exit_report) continue;
        NevaThread* oldest = selected.child;
        if (!oldest->resources_released || oldest->lifecycle_refs != 0
            || sched_thread_handed_off_locked(oldest)
            || parent->lifecycle_refs == UINT16_MAX) {
            return;
        }
        parent->lifecycle_refs++;
        consume_child_report_locked(parent, oldest, 0);
        completion->parent = parent;
        completion->child = oldest;
        return;
    }
}

void sched_complete_parent_nonterminal_wait_locked(NevaThread* child) {
    if (!child || child->parent_pid == 0) return;
    for (int i = 0; i < g_sched_thread_count; i++) {
        NevaThread* parent = g_sched_threads[i];
        if (!parent || thread_process_id_locked(parent) != child->parent_pid
            || (parent->state != THREAD_BLOCKED
                && parent->state != THREAD_STOPPED)
            || parent->wait.reason != BLOCK_REASON_CHILD) {
            continue;
        }
        ChildWaitQuery query = child_wait_query_from_thread(parent);
        SelectedChildReport selected;
        int matching = 0;
        if (find_child_report_locked(parent, &query, &selected, &matching)
            && !selected.exit_report) {
            consume_nonterminal_report_locked(
                parent, selected.child, selected.report_index, 1);
        }
        return;
    }
}

static ChildWaitOutcome classify_child_wait_locked(
    const NevaThread* parent, const ChildWaitQuery* query,
    const SelectedChildReport* selected, int matching_children,
    uint64_t deadline_ns) {
    if (parent->state >= THREAD_DYING) return CHILD_WAIT_DYING;
    if (selected->child && selected->exit_report) return CHILD_WAIT_EXITED;
    if (selected->child) return CHILD_WAIT_NONTERMINAL;
    if (!matching_children) return CHILD_WAIT_NO_CHILD;
    if ((query->options & WAIT_NOHANG) != 0) return CHILD_WAIT_WOULD_BLOCK;
    if (sched_deliverable_signal_locked(parent)) return CHILD_WAIT_INTERRUPTED;
    if (deadline_ns != NEVA_DEADLINE_INFINITE
        && timekeeping_monotonic_ns() >= deadline_ns) {
        return CHILD_WAIT_TIMED_OUT;
    }
    if (parent->wait.reason != BLOCK_REASON_NONE) return CHILD_WAIT_BUSY;
    return CHILD_WAIT_BLOCK;
}

static NevaStatus scheduler_wait_child_selected(
    NevaThread* parent, const ChildWaitQuery* query, uint64_t deadline_ns,
    TrapFrame* frame, int* blocked_out) {
    if (!parent || !query || !frame || !blocked_out) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    sched_reap_deferred();
    *blocked_out = 0;
    uint64_t flags = spinlock_acquire_irqsave(&g_sched_lock);
    SelectedChildReport selected;
    int matching_children = 0;
    (void)find_child_report_locked(parent, query, &selected, &matching_children);
    NevaThread* free_thread = NULL;
    NevaStatus status = NEVA_STATUS_OK;
    int wake_cpu = -1;

    switch (classify_child_wait_locked(parent, query, &selected,
                                       matching_children, deadline_ns)) {
    case CHILD_WAIT_DYING:
        status = NEVA_STATUS_CANCELLED;
        *blocked_out = 1;
        break;
    case CHILD_WAIT_EXITED:
        consume_child_report_locked(parent, selected.child, 0);
        if (selected.child->lifecycle_refs == 0
            && !sched_thread_handed_off_locked(selected.child)) {
            for (int i = 0; i < g_sched_thread_count; i++) {
                if (g_sched_threads[i] == selected.child) {
                    g_sched_threads[i] = NULL;
                    free_thread = selected.child;
                    break;
                }
            }
        }
        break;
    case CHILD_WAIT_NONTERMINAL:
        consume_nonterminal_report_locked(parent, selected.child,
                                          selected.report_index, 0);
        break;
    case CHILD_WAIT_NO_CHILD:
        status = NEVA_STATUS_NO_CHILD;
        break;
    case CHILD_WAIT_WOULD_BLOCK:
        status = NEVA_STATUS_WOULD_BLOCK;
        break;
    case CHILD_WAIT_INTERRUPTED:
        status = NEVA_STATUS_INTERRUPTED;
        break;
    case CHILD_WAIT_TIMED_OUT:
        status = NEVA_STATUS_TIMED_OUT;
        break;
    case CHILD_WAIT_BUSY:
        status = NEVA_STATUS_BUSY;
        break;
    case CHILD_WAIT_BLOCK:
        parent->wait.reason = BLOCK_REASON_CHILD;
        parent->wait.deadline_ns = deadline_ns;
        parent->wait.child_selector = query->selector_type == 0
            ? (uint32_t)query->selector_id : 0;
        parent->wait.child_options = query->options;
        parent->wait.child_selector_type = query->selector_type;
        parent->wait.child_selector_id = query->selector_id;
        parent->wait.child_selector_generation = query->selector_generation;
        sched_deadline_enqueue_locked(parent);
        if (parent == g_sched_deadline_head) {
            wake_cpu = sched_timer_wake_target_locked(deadline_ns);
        }
        sched_mark_blocked_locked(parent);
        *blocked_out = 1;
        break;
    }

    spinlock_release(&g_sched_lock);
    spinlock_irq_restore(flags);
    sched_wake_idle_cpu_if_needed(wake_cpu);
    if (free_thread) kfree_thread_owned(free_thread);
    return status;
}

NevaStatus scheduler_wait_child(NevaThread* parent, uint32_t child_selector,
                                uint32_t options, uint64_t deadline_ns,
                                TrapFrame* frame, int* blocked_out) {
    ChildWaitQuery query = {
        .selector_type = 0,
        .selector_id = child_selector,
        .selector_generation = 0,
        .options = options,
    };
    return scheduler_wait_child_selected(
        parent, &query, deadline_ns, frame, blocked_out);
}

NevaStatus scheduler_wait_child_capability(
    NevaThread* parent, uint32_t selector_type, uint64_t selector_id,
    uint32_t selector_generation, uint32_t options, uint64_t deadline_ns,
    TrapFrame* frame, int* blocked_out) {
    if ((selector_type != NEVA_OBJECT_PROCESS
         && selector_type != NEVA_OBJECT_PROCESS_GROUP)
        || selector_id == 0 || selector_generation == 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    ChildWaitQuery query = {
        .selector_type = selector_type,
        .selector_id = selector_id,
        .selector_generation = selector_generation,
        .options = options,
    };
    return scheduler_wait_child_selected(
        parent, &query, deadline_ns, frame, blocked_out);
}

int sched_transition_report_capacity_locked(const NevaThread* thread) {
    return !sched_parent_thread_locked(thread)
        || thread->child_report_count < NEVA_PROCESS_REPORT_MAX;
}

void sched_enqueue_transition_report_locked(NevaThread* thread,
                                            uint32_t kind,
                                            int32_t status,
                                            uint64_t sequence) {
    NevaThread* parent = sched_parent_thread_locked(thread);
    if (!parent) return;
    KASSERT(thread->child_report_count < NEVA_PROCESS_REPORT_MAX + 1U, "child report overflow");
    uint32_t slot = (thread->child_report_head + thread->child_report_count)
        % (NEVA_PROCESS_REPORT_MAX + 1U);
    thread->child_reports[slot] = (ChildStateReport){
        .order = g_sched_next_wait_sequence++,
        .sequence = sequence,
        .process_generation = service_process_generation(thread),
        .kind = kind,
        .status = status,
    };
    if (g_sched_next_wait_sequence == 0) g_sched_next_wait_sequence = 1;
    thread->child_report_count++;
    sched_complete_parent_nonterminal_wait_locked(thread);
    sched_notify_sigchld_locked(thread);
}
