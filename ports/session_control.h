#pragma once

#include <stdint.h>

// EL0 session-manager RPC surface. These methods intentionally share the
// UID-scoped catalog Remote: possession scopes the request to one login
// session, and sessiond still validates the exact calling Process membership.
typedef enum {
    SESSION_CONTROL_RPC_GETPGRP = 16,
    SESSION_CONTROL_RPC_GETPGID = 17,
    SESSION_CONTROL_RPC_GETSID = 18,
    SESSION_CONTROL_RPC_SETPGID = 19,
    SESSION_CONTROL_RPC_SETSID = 20,
    SESSION_CONTROL_RPC_KILLPG = 21,
    SESSION_CONTROL_RPC_CREATE_JOB = 22,
    SESSION_CONTROL_RPC_DUP_OWN_GROUP = 23,
    SESSION_CONTROL_RPC_JOIN_JOB = 24,
    SESSION_CONTROL_RPC_SET_FOREGROUND = 25,
    SESSION_CONTROL_RPC_DUP_TTY_CONTROLLER = 26,
} SessionControlRpc;

static inline uint32_t neva_session_control_method_mask(uint32_t method) {
    return method < SESSION_CONTROL_RPC_GETPGRP
            || method > SESSION_CONTROL_RPC_DUP_TTY_CONTROLLER
        ? 0U : 1U << (method - 1U);
}
