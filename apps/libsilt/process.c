//
// libsilt — POSIX-subset process-group and session calls
//

#include "libsilt.h"

#include "libneva.h"
#include "session_control.h"

static uint32_t session_remote(void) {
    NevaStartupHandleV1 record;
    return neva_startup_find("catalog", &record) == NEVA_STATUS_OK
            && record.object_type == NEVA_OBJECT_TYPE_REMOTE_OBJECT
        ? record.handle : NEVA_INVALID_HANDLE;
}

static int session_call(uint32_t method, int first, int second) {
    uint32_t remote = session_remote();
    if (!remote) return NEVA_STATUS_NOT_FOUND;
    NevaServiceResult result = sys_service_call(
        remote, method, (uint64_t)(uint32_t)first,
        (uint64_t)(uint32_t)second, 0, 0, NEVA_DEADLINE_INFINITE);
    return (int)(int64_t)result.value;
}

int getpgrp(void) {
    return session_call(SESSION_CONTROL_RPC_GETPGRP, 0, 0);
}

int getpgid(int pid) {
    return session_call(SESSION_CONTROL_RPC_GETPGID, pid, 0);
}

int getsid(int pid) {
    return session_call(SESSION_CONTROL_RPC_GETSID, pid, 0);
}

int setpgid(int pid, int process_group) {
    return session_call(SESSION_CONTROL_RPC_SETPGID, pid, process_group);
}

int setsid(void) {
    return session_call(SESSION_CONTROL_RPC_SETSID, 0, 0);
}

int killpg(int process_group, int signal_number) {
    return session_call(
        SESSION_CONTROL_RPC_KILLPG, process_group, signal_number);
}
