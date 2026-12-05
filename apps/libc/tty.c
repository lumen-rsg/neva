//
// apps/libc/tty.c — TTY slave I/O and foreground process-group helpers
//

#include "libc_internal.h"
#include "session_control.h"

static uint32_t g_neva_tty_event;
static uint32_t g_neva_tty_group;

uint32_t neva_tty_handle(void) {
    static uint32_t handle;
    static int resolved;
    if (!resolved) {
        NevaStartupHandleV1 record;
        handle = neva_startup_find("tty", &record) == NEVA_STATUS_OK
                && record.object_type == NEVA_OBJECT_TYPE_PTY_SLAVE
            ? record.handle : NEVA_INVALID_HANDLE;
        resolved = 1;
    }
    return handle;
}

static uint32_t neva_tty_group(void) {
    if (!g_neva_tty_group) {
        NevaStartupHandleV1 catalog;
        if (neva_startup_find("catalog", &catalog) == NEVA_STATUS_OK) {
            NevaServiceResult result = sys_service_call(
                catalog.handle, SESSION_CONTROL_RPC_DUP_OWN_GROUP,
                0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
            if (result.status == NEVA_STATUS_OK) {
                g_neva_tty_group = result.handle;
            }
        }
    }
    return g_neva_tty_group;
}

static uint32_t neva_tty_group_transfer(void) {
    uint32_t group = neva_tty_group();
    return group ? sys_handle_dup(
        group, HANDLE_RIGHT_RPC | HANDLE_RIGHT_SIGNAL | HANDLE_RIGHT_TRANSFER)
        : NEVA_INVALID_HANDLE;
}

static uint32_t neva_tty_event(uint32_t tty) {
    if (!g_neva_tty_event && tty) {
        NevaServiceResult result = sys_service_call(
            tty, PTY_SLAVE_RPC_DUP_STATE_EVENT, 0, 0, 0, 0,
            NEVA_DEADLINE_INFINITE);
        if (result.status == NEVA_STATUS_OK) {
            g_neva_tty_event = result.handle;
        }
    }
    return g_neva_tty_event;
}

static NevaStatus neva_tty_wait(uint32_t tty) {
    uint32_t event = neva_tty_event(tty);
    if (!event) return NEVA_STATUS_PEER_CLOSED;
    NevaStatus status = sys_event_wait(event, NEVA_DEADLINE_INFINITE, 0);
    if (status == NEVA_STATUS_PEER_RESTARTED
        || status == NEVA_STATUS_PEER_CLOSED
        || status == NEVA_STATUS_CANCELLED) {
        (void)sys_handle_close(event);
        g_neva_tty_event = NEVA_INVALID_HANDLE;
        // The Remote is restart-stable.  Let the caller retry the operation;
        // a subsequent wait duplicates the replacement binding's Event.
        return NEVA_STATUS_OK;
    }
    return status;
}

int neva_tty_read_byte(uint32_t tty) {
    for (;;) {
        uint32_t group = neva_tty_group_transfer();
        NevaServiceResult result = sys_service_call(
            tty, PTY_SLAVE_RPC_READ, 0, 0, group, 0,
            NEVA_DEADLINE_INFINITE);
        if (group) (void)sys_handle_close(group);
        if (result.status > 0) {
            return NEVA_TTY_BYTE_DECODE((uint32_t)result.status);
        }
        if (result.status == 0) return -1;
        if (result.status != NEVA_STATUS_WOULD_BLOCK
            || neva_tty_wait(tty) != NEVA_STATUS_OK) {
            return -2;
        }
    }
}

NevaStatus neva_tty_write_bytes(uint32_t tty, const char* bytes,
                                size_t length) {
    uint8_t payload[NEVA_TTY_IO_MAX];
    while (length > 0) {
        uint32_t count = length > NEVA_TTY_IO_MAX
            ? NEVA_TTY_IO_MAX : (uint32_t)length;
        memcpy(payload, bytes, count);
        uint32_t group = neva_tty_group_transfer();
        NevaServiceResult result = sys_service_call(
            tty, PTY_SLAVE_RPC_WRITE, (uint64_t)(uintptr_t)payload,
            0, group, count, NEVA_DEADLINE_INFINITE);
        if (group) (void)sys_handle_close(group);
        if (result.status == NEVA_STATUS_WOULD_BLOCK) {
            NevaStatus waited = neva_tty_wait(tty);
            if (waited != NEVA_STATUS_OK) return waited;
            continue;
        }
        if (result.status != NEVA_STATUS_OK) return result.status;
        bytes += count;
        length -= count;
    }
    return NEVA_STATUS_OK;
}

NevaStatus neva_tty_set_foreground(uint32_t tty, uint32_t group) {
    NevaProcessGroupInfoV1 info;
    if (!tty || !group
        || (NevaStatus)(int64_t)sys_rpc(
               group, PROCESS_GROUP_RPC_QUERY,
               (uint64_t)(uintptr_t)&info, sizeof(info)) != NEVA_STATUS_OK) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint32_t transfer = sys_handle_dup(
        group, HANDLE_RIGHT_RPC | HANDLE_RIGHT_SIGNAL | HANDLE_RIGHT_INSPECT
            | HANDLE_RIGHT_TRANSFER);
    if (!transfer) return NEVA_STATUS_ACCESS_DENIED;
    // UART foreground changes pass through the session manager so it retains
    // the exact group authority needed if ttyd restarts. Sessiond itself has
    // no startup catalog and uses the direct terminal operation below.
    NevaStartupHandleV1 catalog;
    NevaServiceResult query = sys_service_call(
        tty, PTY_SLAVE_RPC_QUERY, 0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
    if ((int64_t)query.value >= 0 && (query.value & NEVA_TTY_STATE_UART)
        && neva_startup_find("catalog", &catalog) == NEVA_STATUS_OK) {
        NevaServiceResult changed = sys_service_call(
            catalog.handle, SESSION_CONTROL_RPC_SET_FOREGROUND,
            info.generation, info.session_id, transfer, 0,
            NEVA_DEADLINE_INFINITE);
        (void)sys_handle_close(transfer);
        return changed.status;
    }
    NevaTtyForegroundV1 request = {
        .magic = NEVA_TTY_CONTROL_MAGIC,
        .version = NEVA_TTY_ABI_VERSION,
        .size = sizeof(request),
        .process_group_handle = transfer,
        .expected_group_generation = info.generation,
        .session_id = info.session_id,
    };
    NevaServiceResult result = sys_service_call(
        tty, PTY_SLAVE_RPC_SET_FOREGROUND,
        (uint64_t)(uintptr_t)&request, 0, transfer, sizeof(request),
        NEVA_DEADLINE_INFINITE);
    (void)sys_handle_close(transfer);
    return result.status;
}
