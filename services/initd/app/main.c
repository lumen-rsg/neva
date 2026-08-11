#include "initd/manifest.h"
#include "initd/supervisor.h"
#include "legacy_backend.h"
#include "libneva.h"

#include <stddef.h>
#include <stdint.h>

#define INITD_MANIFEST_PATH "/etc/neva/initd.manifest"
#define INITD_MANIFEST_BUFFER_SIZE (128U * 1024U)
#define INITD_CONTROL_READY 1U
#define INITD_CONTROL_WATCHDOG 2U

static uint8_t g_manifest_bytes[INITD_MANIFEST_BUFFER_SIZE];
static InitManifest g_manifest;
static InitSupervisor g_supervisor;

static uint64_t now_ms(void) {
    // Transitional fixed handle. B1 replaces this with a named clock
    // capability in NevaBootstrapInfoV1.
    return sys_rpc(3, SYSTEM_RPC_UPTIME, 0, 0);
}

static int read_manifest(void) {
    uint32_t vfs = sys_ns_lookup("ramfs");
    if (vfs == 0) return -1;
    uint32_t file = (uint32_t)sys_rpc(
        vfs, VFS_RPC_OPEN, (uint64_t)INITD_MANIFEST_PATH, 0);
    sys_handle_close(vfs);
    if (file == 0) return -1;

    uint64_t size = sys_rpc(file, FILE_RPC_SIZE, 0, 0);
    if (size == 0 || size > sizeof(g_manifest_bytes)) {
        sys_handle_close(file);
        return -1;
    }
    size_t offset = 0;
    while (offset < (size_t)size) {
        size_t remaining = (size_t)size - offset;
        size_t chunk = remaining > FILE_RPC_IO_MAX
            ? FILE_RPC_IO_MAX : remaining;
        uint64_t read = sys_rpc(file, FILE_RPC_READ,
                                (uint64_t)(g_manifest_bytes + offset), chunk);
        if (read == 0 || read == (uint64_t)-1 || read > chunk) {
            sys_handle_close(file);
            return -1;
        }
        offset += (size_t)read;
    }
    sys_handle_close(file);
    return init_manifest_parse(g_manifest_bytes, offset, &g_manifest)
            == INIT_STATUS_OK
        ? 0 : -1;
}

static void poll_control(void) {
    IpcMessage message;
    while (sys_ipc_poll(&message) != (uint64_t)-1) {
        int unit = init_supervisor_find_cookie(
            &g_supervisor, message.from_pid);
        InitStatus status = INIT_STATUS_STALE;
        if (unit >= 0) {
            uint32_t generation = (uint32_t)message.arg0;
            uint64_t current = now_ms();
            if (message.method == INITD_CONTROL_READY) {
                status = init_supervisor_notify_ready(
                    &g_supervisor, (uint16_t)unit, generation, current);
            } else if (message.method == INITD_CONTROL_WATCHDOG) {
                status = init_supervisor_notify_watchdog(
                    &g_supervisor, (uint16_t)unit, generation, current);
            } else {
                status = INIT_STATUS_INVALID_ARGUMENT;
            }
        }
        if (message.handle != 0) sys_handle_close(message.handle);
        sys_ipc_reply((uint64_t)(int64_t)status, 0);
    }
}

static void poll_children(void) {
    for (;;) {
        NevaWaitResult report = sys_wait_raw(
            0, WAIT_REPORT_EXITED | WAIT_NOHANG, NEVA_DEADLINE_INFINITE);
        if (report.status == NEVA_STATUS_WOULD_BLOCK
            || report.status == NEVA_STATUS_NO_CHILD) {
            return;
        }
        if (report.status != NEVA_STATUS_OK) return;
        int unit = init_supervisor_find_cookie(
            &g_supervisor, report.child_pid);
        if (unit < 0) continue;
        InitUnitResult result = report.exit_status == 0
            ? INIT_RESULT_SUCCESS : INIT_RESULT_EXIT_CODE;
        InitUnitRuntime* runtime = &g_supervisor.units[unit];
        (void)init_supervisor_notify_exit(
            &g_supervisor, (uint16_t)unit, runtime->generation, result,
            now_ms());
    }
}

void main(void) {
    neva_println("initd: starting staged service manager");
    if (read_manifest() < 0) {
        neva_println("initd: manifest validation failed");
        sys_exit(1);
    }
    InitBackend backend = initd_legacy_backend();
    if (init_supervisor_init(&g_supervisor, &g_manifest, backend)
            != INIT_STATUS_OK
        || init_supervisor_start(&g_supervisor, "default.target", now_ms())
            != INIT_STATUS_OK) {
        neva_println("initd: default transaction failed");
        sys_exit(1);
    }

    while (1) {
        poll_control();
        poll_children();
        (void)init_supervisor_step(&g_supervisor, now_ms());
        sys_sleep(10);
    }
}
