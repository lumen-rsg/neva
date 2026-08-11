#pragma once

#include "transaction.h"

#include <stdint.h>

typedef enum {
    INIT_STATE_INACTIVE = 0,
    INIT_STATE_QUEUED,
    INIT_STATE_STARTING,
    INIT_STATE_READY,
    INIT_STATE_STOPPING,
    INIT_STATE_BACKOFF,
    INIT_STATE_FAILED,
} InitUnitState;

typedef enum {
    INIT_RESULT_NONE = 0,
    INIT_RESULT_SUCCESS,
    INIT_RESULT_EXIT_CODE,
    INIT_RESULT_SIGNAL,
    INIT_RESULT_START_TIMEOUT,
    INIT_RESULT_STOP_TIMEOUT,
    INIT_RESULT_WATCHDOG,
    INIT_RESULT_DEPENDENCY,
    INIT_RESULT_RATE_LIMIT,
    INIT_RESULT_PROTOCOL,
    INIT_RESULT_RESOURCE,
} InitUnitResult;

typedef struct {
    InitStatus (*start)(void* context, const InitManifest* manifest,
                        uint16_t unit, uint32_t generation,
                        uint64_t* process_cookie);
    InitStatus (*request_stop)(void* context, uint16_t unit,
                               uint32_t generation, uint64_t process_cookie,
                               int force);
    void (*terminal_action)(void* context, uint16_t unit,
                            InitCriticalAction action,
                            InitUnitResult result);
} InitBackendVTable;

typedef struct {
    const InitBackendVTable* vtable;
    void* context;
} InitBackend;

typedef struct {
    InitUnitState state;
    InitUnitResult result;
    uint32_t generation;
    uint64_t process_cookie;
    uint64_t state_since_ms;
    uint64_t deadline_ms;
    uint64_t restart_at_ms;
    uint64_t ready_since_ms;
    uint64_t start_window_ms;
    uint32_t start_count;
    uint32_t backoff_ms;
    uint8_t desired_active;
    uint8_t transaction_member;
    uint8_t stop_for_failure;
} InitUnitRuntime;

typedef struct {
    const InitManifest* manifest;
    InitBackend backend;
    InitTransaction transaction;
    InitUnitRuntime units[INITD_MAX_UNITS];
    uint8_t transaction_active;
    uint8_t shutdown_active;
    int16_t shutdown_cursor;
    InitCriticalAction terminal_action;
    InitStatus transaction_result;
} InitSupervisor;

InitStatus init_supervisor_init(InitSupervisor* supervisor,
                                const InitManifest* manifest,
                                InitBackend backend);
InitStatus init_supervisor_start(InitSupervisor* supervisor,
                                 const char* root_name, uint64_t now_ms);
InitStatus init_supervisor_step(InitSupervisor* supervisor, uint64_t now_ms);
InitStatus init_supervisor_shutdown(InitSupervisor* supervisor,
                                    uint64_t now_ms);
InitStatus init_supervisor_notify_ready(InitSupervisor* supervisor,
                                        uint16_t unit, uint32_t generation,
                                        uint64_t now_ms);
InitStatus init_supervisor_notify_watchdog(InitSupervisor* supervisor,
                                           uint16_t unit, uint32_t generation,
                                           uint64_t now_ms);
InitStatus init_supervisor_notify_exit(InitSupervisor* supervisor,
                                       uint16_t unit, uint32_t generation,
                                       InitUnitResult result,
                                       uint64_t now_ms);
int init_supervisor_find_cookie(const InitSupervisor* supervisor,
                                uint64_t process_cookie);
