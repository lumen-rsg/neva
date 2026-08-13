#include "initd/manifest.h"
#include "initd/supervisor.h"
#include "capability_backend.h"
#include "libneva.h"

#include <stddef.h>
#include <stdint.h>

#define INITD_MANIFEST_BUFFER_SIZE (128U * 1024U)

static uint8_t g_manifest_bytes[INITD_MANIFEST_BUFFER_SIZE];
static InitManifest g_manifest;
static InitSupervisor g_supervisor;
static InitCapabilityBackend g_backend;

static uint32_t startup_handle(const char* name, uint32_t type) {
    NevaStartupHandleV1 record;
    if (neva_startup_find(name, &record) != NEVA_STATUS_OK
        || (type != 0 && record.object_type != type)) {
        return NEVA_INVALID_HANDLE;
    }
    return record.handle;
}

static uint64_t now_ms(void) {
    return sys_rpc(g_backend.system, SYSTEM_RPC_UPTIME, 0, 0);
}

static int read_manifest(void) {
    uint32_t file = (uint32_t)sys_rpc(
        g_backend.bundle, BOOT_BUNDLE_RPC_OPEN_MANIFEST,
        (uint64_t)(uintptr_t)"manifest.base", 13);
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

static int verify_bundle_object(void) {
    NevaBootBundleInfoV1 info;
    NevaBootArtifactV1 artifacts[NEVA_BOOT_ARTIFACT_MAX];
    int64_t status = (int64_t)sys_rpc(
        g_backend.bundle, BOOT_BUNDLE_RPC_VERIFY,
        (uint64_t)(uintptr_t)&info, sizeof(info));
    if (status != NEVA_STATUS_OK || info.magic != NEVA_BOOT_INFO_MAGIC
        || info.version != NEVA_SERVICE_ABI_VERSION || info.size != sizeof(info)
        || info.flags != 0 || info.artifact_count != 14 || info.bundle_id == 0
        || info.rollback_index != 0) {
        return -1;
    }
    status = (int64_t)sys_rpc(
        g_backend.bundle, BOOT_BUNDLE_RPC_LIST,
        (uint64_t)(uintptr_t)artifacts, NEVA_BOOT_ARTIFACT_MAX);
    return status == (int64_t)info.artifact_count ? 0 : -1;
}

static int verify_activation_restart(void) {
    int unit = init_manifest_find_unit(&g_manifest, "compositor.service");
    if (unit < 0 || !g_backend.process[unit]
        || !g_backend.activation_remote[unit]) {
        return -1;
    }
    NevaRemoteObjectInfoV1 before;
    if ((NevaStatus)(int64_t)sys_rpc(
            g_backend.activation_remote[unit], REMOTE_OBJECT_RPC_QUERY,
            (uint64_t)(uintptr_t)&before, sizeof(before)) != NEVA_STATUS_OK) {
        return -2;
    }
    if ((NevaStatus)(int64_t)sys_rpc(
            g_backend.process[unit], PROCESS_RPC_TERMINATE,
            INIT_RESULT_SIGNAL, 0) != NEVA_STATUS_OK) {
        return -3;
    }

    uint64_t deadline_ms = now_ms() + 5000U;
    while (g_backend.process[unit] && now_ms() < deadline_ms) {
        uint64_t current = now_ms();
        initd_capability_poll_controls(&g_backend, &g_supervisor, current);
        initd_capability_poll_processes(&g_backend, &g_supervisor, current);
        (void)init_supervisor_step(&g_supervisor, current);
        sys_sleep(1);
    }
    if (g_backend.process[unit]) return -4;

    int64_t slot = sys_service_async_call(
        g_backend.activation_remote[unit], SERVICE_ACTIVATION_RPC_RESOLVE,
        0, 0, 0, 0, deadline_ms * 1000000ULL);
    if (slot < 0) return -5;

    while (now_ms() < deadline_ms) {
        uint64_t current = now_ms();
        initd_capability_poll_controls(&g_backend, &g_supervisor, current);
        initd_capability_poll_processes(&g_backend, &g_supervisor, current);
        (void)init_supervisor_step(&g_supervisor, current);
        if (g_supervisor.units[unit].state == INIT_STATE_READY
            && g_supervisor.units[unit].generation > 1U) {
            break;
        }
        sys_sleep(1);
    }
    if (g_supervisor.units[unit].state != INIT_STATE_READY) return -6;

    NevaServiceResult resolved = sys_service_wait(
        (uint64_t)slot, deadline_ms * 1000000ULL);
    NevaRemoteObjectInfoV1 after;
    int valid = resolved.status == NEVA_STATUS_OK && resolved.handle != 0
        && (NevaStatus)(int64_t)sys_rpc(
               g_backend.activation_remote[unit], REMOTE_OBJECT_RPC_QUERY,
               (uint64_t)(uintptr_t)&after, sizeof(after)) == NEVA_STATUS_OK
        && after.generation > before.generation;
    if (resolved.handle) (void)sys_handle_close(resolved.handle);
    return valid ? 0 : -7;
}

void main(void) {
    neva_println("initd: capability-native service manager starting");
    const NevaStartupInfoV1* startup =
        (const NevaStartupInfoV1*)(uintptr_t)USER_STARTUP_INFO_BASE;
    if (startup->unit_id == 0xB2DEADU) sys_exit(77);
    // Resolve the immutable bootstrap authorities before interpreting policy.
    g_backend.bundle = startup_handle("bundle", NEVA_OBJECT_TYPE_BOOT_BUNDLE);
    g_backend.system = startup_handle("system", 0);
    if (!g_backend.bundle || !g_backend.system) sys_exit(1);
    if (verify_bundle_object() < 0) {
        neva_println("initd: BootBundle object verification failed");
        sys_exit(1);
    }
    neva_println("B2_BOOT_BUNDLE_OBJECT: PASS");
    if (read_manifest() < 0) {
        neva_println("initd: manifest validation failed");
        sys_exit(1);
    }
    InitStatus status = initd_capability_backend_init(&g_backend, &g_manifest);
    if (status == INIT_STATUS_OK) {
        status = init_supervisor_init(
            &g_supervisor, &g_manifest, initd_capability_backend(&g_backend));
    }
    if (status == INIT_STATUS_OK) {
        status = init_supervisor_start(
            &g_supervisor, "default.target", now_ms());
    }
    if (status != INIT_STATUS_OK) {
        neva_print("initd: transaction status=");
        neva_print_int((uint64_t)(int64_t)status);
        neva_putc('\n');
        neva_println("initd: default transaction failed");
        sys_exit(1);
    }

    while (1) {
        uint64_t current = now_ms();
        initd_capability_poll_controls(&g_backend, &g_supervisor, current);
        initd_capability_poll_processes(&g_backend, &g_supervisor, current);
        (void)init_supervisor_step(&g_supervisor, current);
        if (!g_supervisor.transaction_active
            && g_supervisor.units[g_supervisor.transaction.root_unit].state
                   == INIT_STATE_READY) {
            neva_println("B2_INITD_READY: PASS");
            break;
        }
        sys_sleep(1);
    }
    int restart_check = verify_activation_restart();
    if (restart_check < 0) {
        neva_println("B3_ACTIVATION_RESTART: FAIL");
        neva_print("B3_ACTIVATION_RESTART: stage=");
        neva_print_int((uint64_t)(-restart_check));
        neva_putc('\n');
        sys_exit(1);
    }
    neva_println("B3_ACTIVATION_RESTART: PASS");
    neva_println("B3_INITD_READY: PASS");
    while (1) {
        uint64_t current = now_ms();
        initd_capability_poll_controls(&g_backend, &g_supervisor, current);
        initd_capability_poll_processes(&g_backend, &g_supervisor, current);
        (void)init_supervisor_step(&g_supervisor, current);
        sys_sleep(1);
    }
}
