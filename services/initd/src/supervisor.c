#include "initd/supervisor.h"

#include <stddef.h>

static uint64_t add_deadline(uint64_t now_ms, uint32_t duration_ms) {
    if ((uint64_t)duration_ms > UINT64_MAX - now_ms) return UINT64_MAX;
    return now_ms + duration_ms;
}

static uint32_t doubled_backoff(uint32_t current, uint32_t maximum) {
    if (current == 0 || maximum == 0) return current;
    if (current >= maximum) return maximum;
    if (current > maximum - current) return maximum;
    uint32_t doubled = current + current;
    return doubled > maximum ? maximum : doubled;
}

static int result_is_failure(InitUnitResult result) {
    return result != INIT_RESULT_NONE && result != INIT_RESULT_SUCCESS;
}

static int should_restart(const InitUnit* unit, InitUnitResult result) {
    return unit->restart == INIT_RESTART_ALWAYS
        || (unit->restart == INIT_RESTART_ON_FAILURE
            && result_is_failure(result));
}

static void activate_recovery_targets(InitSupervisor* supervisor,
                                      uint16_t failed_unit,
                                      uint64_t now_ms) {
    for (uint16_t index = 0; index < supervisor->manifest->edge_count; index++) {
        const InitEdge* edge = &supervisor->manifest->edges[index];
        if (edge->source != failed_unit || edge->type != INIT_EDGE_ON_FAILURE) {
            continue;
        }
        InitUnitRuntime* recovery = &supervisor->units[edge->target];
        recovery->desired_active = 1;
        recovery->transaction_member = 1;
        if (recovery->state == INIT_STATE_INACTIVE
            || recovery->state == INIT_STATE_FAILED) {
            recovery->state = INIT_STATE_QUEUED;
            recovery->result = INIT_RESULT_NONE;
            recovery->state_since_ms = now_ms;
        }
    }
}

static void publish_terminal_failure(InitSupervisor* supervisor,
                                     uint16_t unit_index,
                                     InitUnitResult result,
                                     uint64_t now_ms) {
    const InitUnit* unit = &supervisor->manifest->units[unit_index];
    activate_recovery_targets(supervisor, unit_index, now_ms);
    if ((unit->flags & INITD_UNIT_FLAG_CRITICAL) != 0
        && unit->critical_action != INIT_CRITICAL_NONE
        && supervisor->terminal_action == INIT_CRITICAL_NONE) {
        supervisor->terminal_action = unit->critical_action;
        if (supervisor->backend.vtable->terminal_action) {
            supervisor->backend.vtable->terminal_action(
                supervisor->backend.context, unit_index,
                unit->critical_action, result);
        }
    }
}

static void schedule_restart(InitUnitRuntime* runtime, const InitUnit* unit,
                             uint64_t now_ms) {
    uint32_t delay = runtime->backoff_ms;
    if (delay == 0) delay = unit->restart_delay_ms;
    runtime->restart_at_ms = add_deadline(now_ms, delay);
    runtime->backoff_ms = doubled_backoff(
        delay, unit->restart_backoff_max_ms);
    runtime->state = INIT_STATE_BACKOFF;
    runtime->state_since_ms = now_ms;
    runtime->deadline_ms = 0;
}

static void complete_failure(InitSupervisor* supervisor, uint16_t unit_index,
                             InitUnitResult result, uint64_t now_ms) {
    InitUnitRuntime* runtime = &supervisor->units[unit_index];
    const InitUnit* unit = &supervisor->manifest->units[unit_index];
    runtime->result = result;
    runtime->process_cookie = 0;
    runtime->deadline_ms = 0;
    runtime->stop_for_failure = 0;
    if (runtime->desired_active && should_restart(unit, result)) {
        schedule_restart(runtime, unit, now_ms);
    } else {
        runtime->state = result == INIT_RESULT_SUCCESS
            ? INIT_STATE_INACTIVE : INIT_STATE_FAILED;
        runtime->state_since_ms = now_ms;
        if (result_is_failure(result)) {
            publish_terminal_failure(supervisor, unit_index, result, now_ms);
        }
    }
}

static int rate_limit_allows(InitUnitRuntime* runtime, const InitUnit* unit,
                             uint64_t now_ms) {
    if (runtime->start_count == 0
        || now_ms < runtime->start_window_ms
        || now_ms - runtime->start_window_ms
            >= unit->start_limit_interval_ms) {
        runtime->start_window_ms = now_ms;
        runtime->start_count = 0;
    }
    if (runtime->start_count >= unit->start_limit_burst) return 0;
    runtime->start_count++;
    return 1;
}

static InitStatus begin_unit(InitSupervisor* supervisor, uint16_t unit_index,
                             uint64_t now_ms) {
    InitUnitRuntime* runtime = &supervisor->units[unit_index];
    const InitUnit* unit = &supervisor->manifest->units[unit_index];

    if (unit->kind == INIT_UNIT_TARGET) {
        runtime->generation++;
        if (runtime->generation == 0) runtime->generation = 1;
        runtime->state = INIT_STATE_READY;
        runtime->result = INIT_RESULT_SUCCESS;
        runtime->state_since_ms = now_ms;
        runtime->ready_since_ms = now_ms;
        return INIT_STATUS_OK;
    }

    if (unit->kind == INIT_UNIT_SERVICE
        && !rate_limit_allows(runtime, unit, now_ms)) {
        runtime->state = INIT_STATE_FAILED;
        runtime->result = INIT_RESULT_RATE_LIMIT;
        runtime->state_since_ms = now_ms;
        publish_terminal_failure(
            supervisor, unit_index, INIT_RESULT_RATE_LIMIT, now_ms);
        return INIT_STATUS_RATE_LIMITED;
    }

    runtime->generation++;
    if (runtime->generation == 0) runtime->generation = 1;
    uint64_t process_cookie = 0;
    InitStatus status = supervisor->backend.vtable->start(
        supervisor->backend.context, supervisor->manifest, unit_index,
        runtime->generation, &process_cookie);
    if (status != INIT_STATUS_OK || process_cookie == 0) {
        complete_failure(supervisor, unit_index, INIT_RESULT_RESOURCE, now_ms);
        return status == INIT_STATUS_OK ? INIT_STATUS_BACKEND : status;
    }

    runtime->process_cookie = process_cookie;
    runtime->result = INIT_RESULT_NONE;
    runtime->state_since_ms = now_ms;
    runtime->stop_for_failure = 0;
    if (unit->kind != INIT_UNIT_SERVICE
        || unit->service_type == INIT_SERVICE_SIMPLE) {
        runtime->state = INIT_STATE_READY;
        runtime->result = INIT_RESULT_SUCCESS;
        runtime->ready_since_ms = now_ms;
        runtime->deadline_ms = unit->watchdog_ms == 0 ? 0
            : add_deadline(now_ms, unit->watchdog_ms);
    } else {
        runtime->state = INIT_STATE_STARTING;
        runtime->deadline_ms = add_deadline(now_ms, unit->start_timeout_ms);
    }
    return INIT_STATUS_OK;
}

static int ordering_ready(const InitSupervisor* supervisor,
                          uint16_t unit_index, int* dependency_failed) {
    const InitManifest* manifest = supervisor->manifest;
    *dependency_failed = 0;
    for (uint16_t index = 0; index < manifest->edge_count; index++) {
        const InitEdge* edge = &manifest->edges[index];
        uint16_t predecessor = UINT16_MAX;
        int hard = 0;
        if (edge->source == unit_index
            && (edge->type == INIT_EDGE_REQUIRES
                || edge->type == INIT_EDGE_AFTER)) {
            predecessor = edge->target;
            hard = edge->type == INIT_EDGE_REQUIRES;
        } else if (edge->target == unit_index
                   && edge->type == INIT_EDGE_BEFORE) {
            predecessor = edge->source;
        }
        if (predecessor == UINT16_MAX
            || !supervisor->units[predecessor].transaction_member) {
            continue;
        }

        InitUnitState state = supervisor->units[predecessor].state;
        if (state == INIT_STATE_READY
            || (state == INIT_STATE_INACTIVE
                && supervisor->units[predecessor].result
                       == INIT_RESULT_SUCCESS)) {
            continue;
        }
        if (state == INIT_STATE_FAILED || state == INIT_STATE_INACTIVE) {
            if (hard) {
                *dependency_failed = 1;
                return 0;
            }
            continue;
        }
        return 0;
    }
    return 1;
}

static void request_forced_stop(InitSupervisor* supervisor,
                                uint16_t unit_index,
                                InitUnitResult reason, uint64_t now_ms) {
    InitUnitRuntime* runtime = &supervisor->units[unit_index];
    const InitUnit* unit = &supervisor->manifest->units[unit_index];
    runtime->result = reason;
    runtime->stop_for_failure = 1;
    runtime->state = INIT_STATE_STOPPING;
    runtime->state_since_ms = now_ms;
    runtime->deadline_ms = add_deadline(now_ms, unit->stop_timeout_ms);
    (void)supervisor->backend.vtable->request_stop(
        supervisor->backend.context, unit_index, runtime->generation,
        runtime->process_cookie, 1);
}

static void handle_binding_loss(InitSupervisor* supervisor, uint64_t now_ms) {
    const InitManifest* manifest = supervisor->manifest;
    for (uint16_t index = 0; index < manifest->edge_count; index++) {
        const InitEdge* edge = &manifest->edges[index];
        if (edge->type != INIT_EDGE_BINDS_TO) continue;
        InitUnitRuntime* dependent = &supervisor->units[edge->source];
        InitUnitState provider_state = supervisor->units[edge->target].state;
        if ((dependent->state == INIT_STATE_READY
             || dependent->state == INIT_STATE_STARTING)
            && provider_state != INIT_STATE_READY) {
            request_forced_stop(supervisor, edge->source,
                                INIT_RESULT_DEPENDENCY, now_ms);
        }
    }
}

InitStatus init_supervisor_init(InitSupervisor* supervisor,
                                const InitManifest* manifest,
                                InitBackend backend) {
    if (!supervisor || !manifest || !backend.vtable
        || !backend.vtable->start || !backend.vtable->request_stop) {
        return INIT_STATUS_INVALID_ARGUMENT;
    }
    supervisor->manifest = manifest;
    supervisor->backend = backend;
    supervisor->transaction_active = 0;
    supervisor->shutdown_active = 0;
    supervisor->shutdown_cursor = -1;
    supervisor->terminal_action = INIT_CRITICAL_NONE;
    supervisor->transaction_result = INIT_STATUS_OK;
    supervisor->transaction.root_unit = 0;
    supervisor->transaction.job_count = 0;
    for (uint16_t index = 0; index < INITD_MAX_UNITS; index++) {
        supervisor->transaction.units[index] = 0;
        supervisor->transaction.levels[index] = 0;
        supervisor->transaction.included[index] = 0;
        InitUnitRuntime* runtime = &supervisor->units[index];
        runtime->state = INIT_STATE_INACTIVE;
        runtime->result = INIT_RESULT_NONE;
        runtime->generation = 0;
        runtime->process_cookie = 0;
        runtime->state_since_ms = 0;
        runtime->deadline_ms = 0;
        runtime->restart_at_ms = 0;
        runtime->ready_since_ms = 0;
        runtime->start_window_ms = 0;
        runtime->start_count = 0;
        runtime->backoff_ms = 0;
        runtime->desired_active = 0;
        runtime->transaction_member = 0;
        runtime->stop_for_failure = 0;
    }
    return INIT_STATUS_OK;
}

InitStatus init_supervisor_start(InitSupervisor* supervisor,
                                 const char* root_name, uint64_t now_ms) {
    if (!supervisor || !root_name) return INIT_STATUS_INVALID_ARGUMENT;
    if (supervisor->transaction_active) return INIT_STATUS_BUSY;

    InitStatus status = init_transaction_plan(
        supervisor->manifest, root_name, &supervisor->transaction);
    if (status != INIT_STATUS_OK) return status;

    for (uint16_t index = 0; index < supervisor->manifest->unit_count; index++) {
        InitUnitRuntime* runtime = &supervisor->units[index];
        runtime->transaction_member = supervisor->transaction.included[index];
        if (!runtime->transaction_member) continue;
        runtime->desired_active = 1;
        if (runtime->state == INIT_STATE_INACTIVE
            || runtime->state == INIT_STATE_FAILED) {
            runtime->state = INIT_STATE_QUEUED;
            runtime->result = INIT_RESULT_NONE;
            runtime->state_since_ms = now_ms;
        }
    }
    supervisor->transaction_active = 1;
    supervisor->transaction_result = INIT_STATUS_OK;
    return init_supervisor_step(supervisor, now_ms);
}

InitStatus init_supervisor_step(InitSupervisor* supervisor, uint64_t now_ms) {
    if (!supervisor) return INIT_STATUS_INVALID_ARGUMENT;

    for (uint16_t index = 0; index < supervisor->manifest->unit_count; index++) {
        InitUnitRuntime* runtime = &supervisor->units[index];
        const InitUnit* unit = &supervisor->manifest->units[index];

        if (runtime->state == INIT_STATE_BACKOFF
            && now_ms >= runtime->restart_at_ms) {
            runtime->state = INIT_STATE_QUEUED;
            runtime->state_since_ms = now_ms;
        } else if (runtime->state == INIT_STATE_STARTING
                   && runtime->deadline_ms != 0
                   && now_ms >= runtime->deadline_ms) {
            request_forced_stop(supervisor, index,
                                INIT_RESULT_START_TIMEOUT, now_ms);
        } else if (runtime->state == INIT_STATE_READY
                   && unit->watchdog_ms != 0
                   && runtime->deadline_ms != 0
                   && now_ms >= runtime->deadline_ms) {
            request_forced_stop(supervisor, index,
                                INIT_RESULT_WATCHDOG, now_ms);
        } else if (runtime->state == INIT_STATE_STOPPING
                   && runtime->deadline_ms != 0
                   && now_ms >= runtime->deadline_ms) {
            runtime->result = INIT_RESULT_STOP_TIMEOUT;
            runtime->stop_for_failure = 1;
            runtime->deadline_ms = 0;
            (void)supervisor->backend.vtable->request_stop(
                supervisor->backend.context, index, runtime->generation,
                runtime->process_cookie, 1);
        } else if (runtime->state == INIT_STATE_READY
                   && runtime->backoff_ms != 0
                   && unit->stable_ready_ms != 0
                   && now_ms >= runtime->ready_since_ms
                   && now_ms - runtime->ready_since_ms
                       >= unit->stable_ready_ms) {
            runtime->backoff_ms = unit->restart_delay_ms;
        }
    }

    // A failed hard dependency is terminal for the dependent activation.
    for (uint16_t job = 0;
         !supervisor->shutdown_active
             && job < supervisor->transaction.job_count;
         job++) {
        uint16_t unit = supervisor->transaction.units[job];
        InitUnitRuntime* runtime = &supervisor->units[unit];
        if (runtime->state != INIT_STATE_QUEUED) continue;
        int dependency_failed = 0;
        if (!ordering_ready(supervisor, unit, &dependency_failed)) {
            if (dependency_failed) {
                runtime->state = INIT_STATE_FAILED;
                runtime->result = INIT_RESULT_DEPENDENCY;
                runtime->state_since_ms = now_ms;
            }
            continue;
        }
        (void)begin_unit(supervisor, unit, now_ms);
    }

    // OnFailure targets do not pull into the original transaction. Once a
    // terminal failure explicitly activates one, start it under the same
    // deterministic manifest-index ordering.
    for (uint16_t unit = 0;
         !supervisor->shutdown_active && unit < supervisor->manifest->unit_count;
         unit++) {
        InitUnitRuntime* runtime = &supervisor->units[unit];
        if (runtime->state != INIT_STATE_QUEUED || !runtime->desired_active) {
            continue;
        }
        int listed = 0;
        for (uint16_t job = 0; job < supervisor->transaction.job_count; job++) {
            if (supervisor->transaction.units[job] == unit) listed = 1;
        }
        if (listed) continue;
        int dependency_failed = 0;
        if (ordering_ready(supervisor, unit, &dependency_failed)) {
            (void)begin_unit(supervisor, unit, now_ms);
        }
    }

    handle_binding_loss(supervisor, now_ms);

    if (supervisor->shutdown_active) {
        while (supervisor->shutdown_cursor >= 0) {
            uint16_t unit = supervisor->transaction.units[
                (uint16_t)supervisor->shutdown_cursor];
            InitUnitRuntime* runtime = &supervisor->units[unit];
            if (runtime->state == INIT_STATE_INACTIVE
                || runtime->state == INIT_STATE_FAILED) {
                supervisor->shutdown_cursor--;
                continue;
            }
            if (runtime->state == INIT_STATE_BACKOFF
                || runtime->state == INIT_STATE_QUEUED) {
                runtime->state = INIT_STATE_INACTIVE;
                runtime->result = INIT_RESULT_SUCCESS;
                runtime->state_since_ms = now_ms;
                supervisor->shutdown_cursor--;
                continue;
            }
            const InitUnit* definition = &supervisor->manifest->units[unit];
            if (definition->kind != INIT_UNIT_SERVICE) {
                runtime->state = INIT_STATE_INACTIVE;
                runtime->result = INIT_RESULT_SUCCESS;
                runtime->process_cookie = 0;
                runtime->state_since_ms = now_ms;
                supervisor->shutdown_cursor--;
                continue;
            }
            if (runtime->state != INIT_STATE_STOPPING) {
                runtime->state = INIT_STATE_STOPPING;
                runtime->result = INIT_RESULT_NONE;
                runtime->stop_for_failure = 0;
                runtime->state_since_ms = now_ms;
                runtime->deadline_ms = add_deadline(
                    now_ms, definition->stop_timeout_ms);
                (void)supervisor->backend.vtable->request_stop(
                    supervisor->backend.context, unit, runtime->generation,
                    runtime->process_cookie, 0);
            }
            break;
        }
        if (supervisor->shutdown_cursor < 0) {
            supervisor->shutdown_active = 0;
        }
    }

    if (supervisor->transaction_active) {
        InitUnitRuntime* root =
            &supervisor->units[supervisor->transaction.root_unit];
        if (root->state == INIT_STATE_READY) {
            supervisor->transaction_active = 0;
            supervisor->transaction_result = INIT_STATUS_OK;
        } else if (root->state == INIT_STATE_FAILED) {
            supervisor->transaction_active = 0;
            supervisor->transaction_result = root->result
                    == INIT_RESULT_RATE_LIMIT
                ? INIT_STATUS_RATE_LIMITED : INIT_STATUS_DEPENDENCY;
        }
    }
    return supervisor->transaction_result;
}

InitStatus init_supervisor_shutdown(InitSupervisor* supervisor,
                                    uint64_t now_ms) {
    if (!supervisor) return INIT_STATUS_INVALID_ARGUMENT;
    if (supervisor->shutdown_active) return INIT_STATUS_BUSY;
    supervisor->transaction_active = 0;
    for (uint16_t index = 0; index < supervisor->manifest->unit_count; index++) {
        supervisor->units[index].desired_active = 0;
    }
    supervisor->shutdown_active = 1;
    supervisor->shutdown_cursor = (int16_t)supervisor->transaction.job_count - 1;
    return init_supervisor_step(supervisor, now_ms);
}

InitStatus init_supervisor_notify_ready(InitSupervisor* supervisor,
                                        uint16_t unit, uint32_t generation,
                                        uint64_t now_ms) {
    if (!supervisor || unit >= supervisor->manifest->unit_count) {
        return INIT_STATUS_INVALID_ARGUMENT;
    }
    InitUnitRuntime* runtime = &supervisor->units[unit];
    const InitUnit* definition = &supervisor->manifest->units[unit];
    if (runtime->generation != generation) return INIT_STATUS_STALE;
    if (runtime->state != INIT_STATE_STARTING
        || definition->kind != INIT_UNIT_SERVICE
        || definition->service_type != INIT_SERVICE_NOTIFY) {
        return INIT_STATUS_BAD_STATE;
    }
    runtime->state = INIT_STATE_READY;
    runtime->result = INIT_RESULT_SUCCESS;
    runtime->state_since_ms = now_ms;
    runtime->ready_since_ms = now_ms;
    runtime->deadline_ms = definition->watchdog_ms == 0 ? 0
        : add_deadline(now_ms, definition->watchdog_ms);
    return init_supervisor_step(supervisor, now_ms);
}

InitStatus init_supervisor_notify_watchdog(InitSupervisor* supervisor,
                                           uint16_t unit, uint32_t generation,
                                           uint64_t now_ms) {
    if (!supervisor || unit >= supervisor->manifest->unit_count) {
        return INIT_STATUS_INVALID_ARGUMENT;
    }
    InitUnitRuntime* runtime = &supervisor->units[unit];
    const InitUnit* definition = &supervisor->manifest->units[unit];
    if (runtime->generation != generation) return INIT_STATUS_STALE;
    if (runtime->state != INIT_STATE_READY || definition->watchdog_ms == 0) {
        return INIT_STATUS_BAD_STATE;
    }
    runtime->deadline_ms = add_deadline(now_ms, definition->watchdog_ms);
    return INIT_STATUS_OK;
}

InitStatus init_supervisor_notify_exit(InitSupervisor* supervisor,
                                       uint16_t unit, uint32_t generation,
                                       InitUnitResult result,
                                       uint64_t now_ms) {
    if (!supervisor || unit >= supervisor->manifest->unit_count
        || result == INIT_RESULT_NONE) {
        return INIT_STATUS_INVALID_ARGUMENT;
    }
    InitUnitRuntime* runtime = &supervisor->units[unit];
    const InitUnit* definition = &supervisor->manifest->units[unit];
    if (runtime->generation != generation) return INIT_STATUS_STALE;
    if (runtime->state != INIT_STATE_STARTING
        && runtime->state != INIT_STATE_READY
        && runtime->state != INIT_STATE_STOPPING) {
        return INIT_STATUS_BAD_STATE;
    }

    if (runtime->state == INIT_STATE_READY && definition->stable_ready_ms != 0
        && now_ms >= runtime->ready_since_ms
        && now_ms - runtime->ready_since_ms
            >= definition->stable_ready_ms) {
        runtime->backoff_ms = definition->restart_delay_ms;
    }
    InitUnitResult terminal = runtime->stop_for_failure
        ? runtime->result
        : (supervisor->shutdown_active
           && runtime->state == INIT_STATE_STOPPING)
            ? INIT_RESULT_SUCCESS : result;
    complete_failure(supervisor, unit, terminal, now_ms);
    return init_supervisor_step(supervisor, now_ms);
}

int init_supervisor_find_cookie(const InitSupervisor* supervisor,
                                uint64_t process_cookie) {
    if (!supervisor || process_cookie == 0) return -1;
    for (uint16_t index = 0; index < supervisor->manifest->unit_count; index++) {
        if (supervisor->units[index].process_cookie == process_cookie) {
            return (int)index;
        }
    }
    return -1;
}
