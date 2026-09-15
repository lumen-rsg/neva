#include "initd/manifest.h"
#include "initd/supervisor.h"
#include "capability_backend.h"
#include "libneva.h"
#include "block_service.h"
#include "device_abi.h"
#include "filesystem_service.h"

#include <stddef.h>
#include <stdint.h>

#define VM_FAILURE_METADATA 1U
#define VM_FAILURE_PAGE_TABLE 3U
#define VM_FAILURE_RESOURCE 5U
#define SYSTEM_RPC_VM_FAILURE_ARM 0xF100U
#define SYSTEM_RPC_VM_FAILURE_STATE 0xF101U
#define AUTH_LOGIN 1U
#define INITD_SCRATCH_BLOCK_INDEX 3U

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
        || info.flags != 0 || info.artifact_count != 19 + NEVA_USB_SERVICE || info.bundle_id == 0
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
    NevaStatus query_status = (NevaStatus)(int64_t)sys_rpc(
        g_backend.activation_remote[unit], REMOTE_OBJECT_RPC_QUERY,
        (uint64_t)(uintptr_t)&after, sizeof(after));
    int valid = resolved.status == NEVA_STATUS_OK && resolved.handle != 0
        && query_status == NEVA_STATUS_OK
        && after.generation > before.generation;
    if (!valid) {
        neva_print("B3_ACTIVATION_DIAG: result=");
        neva_print_int((uint64_t)(int64_t)resolved.status);
        neva_print(" handle=");
        neva_print_int(resolved.handle);
        neva_print(" query=");
        neva_print_int((uint64_t)(int64_t)query_status);
        neva_print(" before=");
        neva_print_int(before.generation);
        neva_print(" after=");
        neva_print_int(query_status == NEVA_STATUS_OK ? after.generation : 0);
        neva_putc('\n');
    }
    if (resolved.handle) (void)sys_handle_close(resolved.handle);
    return valid ? 0 : -7;
}

static void poll_runtime(uint64_t current) {
    initd_capability_poll_controls(&g_backend, &g_supervisor, current);
    initd_capability_poll_processes(&g_backend, &g_supervisor, current);
    (void)init_supervisor_step(&g_supervisor, current);
}

static int wait_unit_stopped(int unit, uint64_t deadline_ms) {
    if (unit < 0) return -1;
    while (g_backend.process[unit] && now_ms() < deadline_ms) {
        poll_runtime(now_ms());
        sys_sleep(1);
    }
    return g_backend.process[unit] ? -1 : 0;
}

static int wait_unit_restarted(int unit, uint32_t generation,
                               uint64_t deadline_ms) {
    if (unit < 0) return -1;
    while (now_ms() < deadline_ms) {
        uint64_t current = now_ms();
        poll_runtime(current);
        if (g_backend.process[unit]
            && g_supervisor.units[unit].state == INIT_STATE_READY
            && g_supervisor.units[unit].generation > generation) {
            return 0;
        }
        sys_sleep(1);
    }
    NevaProcessInfoV1 info = { 0 };
    NevaStatus query = g_backend.process[unit]
        ? (NevaStatus)(int64_t)sys_rpc(
              g_backend.process[unit], PROCESS_RPC_QUERY,
              (uint64_t)(uintptr_t)&info, sizeof(info))
        : NEVA_STATUS_BAD_HANDLE;
    neva_print("INITD_RESTART_DIAG: unit=");
    neva_print_int((uint64_t)unit);
    neva_print(" process=");
    neva_print_int(g_backend.process[unit]);
    neva_print(" query=");
    neva_print_int((uint64_t)(int64_t)query);
    neva_print(" process_state=");
    neva_print_int(query == NEVA_STATUS_OK ? info.state : UINT32_MAX);
    neva_print(" supervisor_state=");
    neva_print_int(g_supervisor.units[unit].state);
    neva_print(" generation=");
    neva_print_int(g_supervisor.units[unit].generation);
    neva_print(" expected_after=");
    neva_print_int(generation);
    neva_putc('\n');
    return -1;
}

static int terminate_and_restart(int unit) {
    if (unit < 0 || !g_backend.process[unit]) return -1;
    uint32_t generation = g_supervisor.units[unit].generation;
    if ((NevaStatus)(int64_t)sys_rpc(
            g_backend.process[unit], PROCESS_RPC_TERMINATE,
            INIT_RESULT_SIGNAL, 0) != NEVA_STATUS_OK) {
        return -1;
    }
    return wait_unit_restarted(unit, generation, now_ms() + 10000U);
}

static int read_namespace_handle_path_at(uint32_t namespace_handle,
                                         const char* path, uint64_t offset,
                                         const char* expected) {
    if (!namespace_handle) return -1;
    size_t path_length = strlen(path);
    size_t expected_length = strlen(expected);
    if (path_length > 32 || expected_length > 64) return -1;
    uint8_t payload[sizeof(NevaFsResolveV1) + 32] = { 0 };
    NevaFsResolveV1* resolve = (NevaFsResolveV1*)payload;
    *resolve = (NevaFsResolveV1){
        .magic = NEVA_RESOLVE_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(*resolve),
        .path_offset = sizeof(*resolve),
        .path_length = (uint16_t)path_length,
        .requested_rights = HANDLE_RIGHT_READ_DATA
            | HANDLE_RIGHT_METADATA_READ | HANDLE_RIGHT_RPC
            | HANDLE_RIGHT_TRANSFER,
        .expected_namespace_generation = 1,
    };
    memcpy(payload + sizeof(*resolve), path, path_length);
    NevaServiceResult opened = sys_service_call(
        namespace_handle, NAMESPACE_RPC_RESOLVE,
        (uint64_t)(uintptr_t)payload, 0, 0,
        (uint32_t)(sizeof(*resolve) + path_length),
        NEVA_DEADLINE_INFINITE);
    if (opened.status != NEVA_STATUS_OK || !opened.handle) return -1;

    uint32_t shm = sys_shm_create(4096);
    uint8_t* mapping = shm ? (uint8_t*)sys_shm_map(shm) : NULL;
    uint32_t transfer = shm ? sys_handle_dup(
        shm, HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_TRANSFER) : 0;
    NevaRemoteFileInfoV1 info;
    NevaFileIoV1 io = {
        .magic = NEVA_FILE_IO_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(io),
        .data_region_handle = transfer,
        .offset = offset,
        .data_length = (uint32_t)expected_length,
        .expected_change_generation = 1,
    };
    NevaStatus query = sys_service_call(
        opened.handle, REMOTE_FILE_RPC_QUERY,
        (uint64_t)(uintptr_t)&info, 0, 0, sizeof(info),
        NEVA_DEADLINE_INFINITE).status;
    NevaServiceResult read = query == NEVA_STATUS_OK && transfer
        && mapping && mapping != (void*)-1
        ? sys_service_call(
              opened.handle, REMOTE_FILE_RPC_READ_AT,
              (uint64_t)(uintptr_t)&io, 0, transfer, sizeof(io),
              NEVA_DEADLINE_INFINITE)
        : (NevaServiceResult){ .status = NEVA_STATUS_BAD_STATE };
    (void)sys_handle_close(transfer);
    int valid = read.status == NEVA_STATUS_OK
        && info.magic == NEVA_FILE_INFO_MAGIC
        && info.version == NEVA_FILESYSTEM_ABI_VERSION
        && info.size == sizeof(info)
        && offset <= info.byte_size
        && expected_length <= info.byte_size - offset
        && memcmp(mapping, expected, expected_length) == 0;
    (void)sys_handle_close(opened.handle);
    if (mapping && mapping != (void*)-1) (void)sys_shm_unmap(shm);
    else if (shm) (void)sys_handle_close(shm);
    return valid ? 0 : -1;
}

static int read_namespace_handle_path(uint32_t namespace_handle,
                                      const char* path,
                                      const char* expected) {
    return read_namespace_handle_path_at(
        namespace_handle, path, 0, expected);
}

static NevaStatus namespace_resolve_status(uint32_t namespace_handle,
                                           const char* path,
                                           uint32_t rights) {
    size_t path_length = strlen(path);
    if (!namespace_handle || path_length == 0 || path_length > 32) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint8_t payload[sizeof(NevaFsResolveV1) + 32] = { 0 };
    NevaFsResolveV1* resolve = (NevaFsResolveV1*)payload;
    *resolve = (NevaFsResolveV1){
        .magic = NEVA_RESOLVE_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(*resolve),
        .path_offset = sizeof(*resolve),
        .path_length = (uint16_t)path_length,
        .requested_rights = rights,
        .expected_namespace_generation = 1,
    };
    memcpy(payload + sizeof(*resolve), path, path_length);
    NevaServiceResult result = sys_service_call(
        namespace_handle, NAMESPACE_RPC_RESOLVE,
        (uint64_t)(uintptr_t)payload, 0, 0,
        sizeof(*resolve) + path_length, NEVA_DEADLINE_INFINITE);
    if (result.handle) (void)sys_handle_close(result.handle);
    return result.status;
}

static int read_namespace_path(const char* path, const char* expected) {
    int vfsd = init_manifest_find_unit(&g_manifest, "vfsd.service");
    return vfsd < 0 ? -1 : read_namespace_handle_path(
        g_backend.activation_remote[vfsd], path, expected);
}

static int read_namespace_path_at(const char* path, uint64_t offset,
                                  const char* expected) {
    int vfsd = init_manifest_find_unit(&g_manifest, "vfsd.service");
    return vfsd < 0 ? -1 : read_namespace_handle_path_at(
        g_backend.activation_remote[vfsd], path, offset, expected);
}

static int verify_empty_namespace_restart(void) {
    int client = init_manifest_find_unit(&g_manifest, "block-client.service");
    if (client < 0 || !g_backend.unit_namespace[client]) return -1;
    uint32_t empty = g_backend.unit_namespace[client];
    NevaNamespaceInfoV1 info;
    if (sys_service_call(
            empty, NAMESPACE_RPC_QUERY, (uint64_t)(uintptr_t)&info,
            0, 0, sizeof(info), NEVA_DEADLINE_INFINITE).status
            != NEVA_STATUS_OK
        || info.namespace_id != NEVA_NAMESPACE_UNIT_VIEW_BASE
                                    + (uint32_t)client + 1U
        || info.generation != 1 || info.mount_count != 1
        || info.grant_count != 1
        || (info.rights & (HANDLE_RIGHT_CREATE | HANDLE_RIGHT_WRITE_DATA))
               != (HANDLE_RIGHT_CREATE | HANDLE_RIGHT_WRITE_DATA)) {
        return -1;
    }
    static const char path[] = "nevfs/test.txt";
    uint8_t payload[sizeof(NevaFsResolveV1) + sizeof(path) - 1U] = { 0 };
    NevaFsResolveV1* resolve = (NevaFsResolveV1*)payload;
    *resolve = (NevaFsResolveV1){
        .magic = NEVA_RESOLVE_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(*resolve),
        .path_offset = sizeof(*resolve),
        .path_length = sizeof(path) - 1U,
        .requested_rights = HANDLE_RIGHT_READ_DATA,
        .expected_namespace_generation = 1,
    };
    memcpy(payload + sizeof(*resolve), path, sizeof(path) - 1U);
    NevaServiceResult opened = sys_service_call(
        empty, NAMESPACE_RPC_RESOLVE, (uint64_t)(uintptr_t)payload,
        0, 0, sizeof(payload), NEVA_DEADLINE_INFINITE);
    if (opened.handle) (void)sys_handle_close(opened.handle);
    return opened.status == NEVA_STATUS_NOT_FOUND && !opened.handle
            && sys_service_call(
                   empty, NAMESPACE_RPC_REPLACE_MOUNTS, 0, 0, 0, 0,
                   NEVA_DEADLINE_INFINITE).status == NEVA_STATUS_ACCESS_DENIED
        ? 0 : -1;
}

static int verify_system_ro_namespace_restart(void) {
    int client = init_manifest_find_unit(&g_manifest, "vfs-client.service");
    if (client < 0 || !g_backend.unit_namespace[client]) return -1;
    uint32_t root = g_backend.unit_namespace[client];
    uint32_t expected_rights = HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_ENUMERATE
        | HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_EXECUTE_MAP
        | HANDLE_RIGHT_METADATA_READ;
    NevaNamespaceInfoV1 info;
    if (sys_service_call(
            root, NAMESPACE_RPC_QUERY, (uint64_t)(uintptr_t)&info,
            0, 0, sizeof(info), NEVA_DEADLINE_INFINITE).status
            != NEVA_STATUS_OK
        || info.namespace_id != NEVA_NAMESPACE_UNIT_VIEW_BASE
                                    + (uint32_t)client + 1U
        || info.generation != 1 || info.mount_count != 3
        || info.grant_count != 2
        || (info.rights & expected_rights) != expected_rights
        || info.root_provider_id == 0 || info.root_object_id == 0
        || read_namespace_handle_path(
               root, "/test.txt", "Hello from Neva!") < 0) {
        return -1;
    }
    static const char path[] = "/test.txt";
    uint8_t payload[sizeof(NevaFsResolveV1) + sizeof(path) - 1U] = { 0 };
    NevaFsResolveV1* resolve = (NevaFsResolveV1*)payload;
    *resolve = (NevaFsResolveV1){
        .magic = NEVA_RESOLVE_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(*resolve),
        .path_offset = sizeof(*resolve),
        .path_length = sizeof(path) - 1U,
        .requested_rights = HANDLE_RIGHT_WRITE_DATA,
        .expected_namespace_generation = 1,
    };
    memcpy(payload + sizeof(*resolve), path, sizeof(path) - 1U);
    NevaServiceResult denied = sys_service_call(
        root, NAMESPACE_RPC_RESOLVE, (uint64_t)(uintptr_t)payload,
        0, 0, sizeof(payload), NEVA_DEADLINE_INFINITE);
    if (denied.handle) (void)sys_handle_close(denied.handle);
    return denied.status == NEVA_STATUS_ACCESS_DENIED && !denied.handle
        ? 0 : -1;
}

static int verify_account_namespace_restart(void) {
    int auth = init_manifest_find_unit(&g_manifest, "auth.service");
    if (auth < 0 || !g_backend.unit_namespace[auth]) return -1;
    uint32_t root = g_backend.unit_namespace[auth];
    uint32_t expected_rights = HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_ENUMERATE
        | HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_METADATA_READ;
    NevaNamespaceInfoV1 info;
    if (sys_service_call(
            root, NAMESPACE_RPC_QUERY, (uint64_t)(uintptr_t)&info,
            0, 0, sizeof(info), NEVA_DEADLINE_INFINITE).status
            != NEVA_STATUS_OK
        || info.namespace_id != NEVA_NAMESPACE_UNIT_VIEW_BASE
                                    + (uint32_t)auth + 1U
        || info.generation != 1 || info.mount_count != 2
        || info.grant_count != 2
        || (info.rights & expected_rights) != expected_rights
        || info.root_provider_id == 0 || info.root_object_id == 0
        || read_namespace_handle_path(root, "/etc/passwd", "root:x:") < 0) {
        return -1;
    }
    static const char path[] = "/etc/passwd";
    uint8_t payload[sizeof(NevaFsResolveV1) + sizeof(path) - 1U] = { 0 };
    NevaFsResolveV1* resolve = (NevaFsResolveV1*)payload;
    *resolve = (NevaFsResolveV1){
        .magic = NEVA_RESOLVE_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(*resolve),
        .path_offset = sizeof(*resolve),
        .path_length = sizeof(path) - 1U,
        .requested_rights = HANDLE_RIGHT_WRITE_DATA,
        .expected_namespace_generation = 1,
    };
    memcpy(payload + sizeof(*resolve), path, sizeof(path) - 1U);
    NevaServiceResult denied = sys_service_call(
        root, NAMESPACE_RPC_RESOLVE, (uint64_t)(uintptr_t)payload,
        0, 0, sizeof(payload), NEVA_DEADLINE_INFINITE);
    if (denied.handle) (void)sys_handle_close(denied.handle);
    return denied.status == NEVA_STATUS_ACCESS_DENIED && !denied.handle
            && namespace_resolve_status(
                   root, "/tmp/b6.tmp", HANDLE_RIGHT_READ_DATA)
                   == NEVA_STATUS_NOT_FOUND
        ? 0 : -1;
}

static int verify_auth_account_consumer(void) {
    int auth = init_manifest_find_unit(&g_manifest, "auth.service");
    if (auth < 0 || !g_backend.activation_remote[auth]
        || g_supervisor.units[auth].state != INIT_STATE_READY) {
        return -1;
    }
    NevaServiceResult resolved = sys_service_call(
        g_backend.activation_remote[auth], SERVICE_ACTIVATION_RPC_RESOLVE,
        0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
    if (resolved.status != NEVA_STATUS_OK || !resolved.handle) return -1;

    static const char request[] = "root\0not-the-password";
    uint32_t token = 0;
    uint64_t result = sys_ipc_call_buf_handle(
        resolved.handle, AUTH_LOGIN, request, sizeof(request),
        0, 0, &token);
    if (token) (void)sys_handle_close(token);
    (void)sys_handle_close(resolved.handle);
    return result == (uint64_t)-1 && token == 0 ? 0 : -1;
}

static int open_scratch_device(uint32_t* device, uint32_t* reset_generation,
                               uint32_t* catalog_generation,
                               uint16_t* catalog_count) {
    if (!device || !reset_generation || !catalog_generation
        || !catalog_count) return -1;
    NevaDeviceCatalogInfoV1 info;
    struct {
        NevaDeviceCatalogListV1 header;
        NevaDeviceCatalogEntryV1 entries[8];
    } listing = {
        .header = {
            .magic = NEVA_DEVICE_CATALOG_LIST_MAGIC,
            .version = NEVA_DEVICE_ABI_VERSION,
            .size = sizeof(NevaDeviceCatalogListV1),
            .entry_capacity = 8,
        },
    };
    if ((NevaStatus)(int64_t)sys_rpc(
            g_backend.devices, DEVICE_CATALOG_RPC_QUERY,
            (uint64_t)(uintptr_t)&info, sizeof(info)) != NEVA_STATUS_OK) {
        return -1;
    }
    listing.header.expected_generation = info.generation;
    if ((NevaStatus)(int64_t)sys_rpc(
            g_backend.devices, DEVICE_CATALOG_RPC_LIST,
            (uint64_t)(uintptr_t)&listing, sizeof(listing)) != NEVA_STATUS_OK) {
        return -1;
    }
    int selected = -1;
    uint32_t blocks_seen = 0;
    for (uint16_t index = 0; index < listing.header.entry_count; index++) {
        if (listing.entries[index].device_class != NEVA_DEVICE_BLOCK) continue;
        if (blocks_seen++ == INITD_SCRATCH_BLOCK_INDEX) {
            selected = index;
            break;
        }
    }
    if (selected < 0) return -1;
    NevaDeviceCatalogEntryV1* entry = &listing.entries[selected];
    NevaDeviceCatalogOpenV1 open = {
        .magic = NEVA_DEVICE_CATALOG_OPEN_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(open),
        .expected_device_id = entry->device_id,
        .expected_generation = info.generation,
        .entry_index = (uint16_t)selected,
        .requested_rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
            | HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_ADMIN,
    };
    int64_t opened = (int64_t)sys_rpc(
        g_backend.devices, DEVICE_CATALOG_RPC_OPEN,
        (uint64_t)(uintptr_t)&open, sizeof(open));
    if (opened <= 0 || opened > UINT32_MAX) return -1;
    NevaDeviceInfoV1 device_info;
    if ((NevaStatus)(int64_t)sys_rpc(
            (uint32_t)opened, DEVICE_RPC_QUERY,
            (uint64_t)(uintptr_t)&device_info, sizeof(device_info))
            != NEVA_STATUS_OK
        || device_info.device_class != NEVA_DEVICE_BLOCK) {
        (void)sys_handle_close((uint32_t)opened);
        return -1;
    }
    *device = (uint32_t)opened;
    *reset_generation = device_info.reset_generation;
    *catalog_generation = info.generation;
    *catalog_count = info.device_count;
    return 0;
}

static int read_memory_state(uint64_t state[4]) {
    return sys_rpc(g_backend.system, SYSTEM_RPC_MEM_INFO,
                   (uint64_t)(uintptr_t)state, 4U * sizeof(uint64_t)) == 4
        ? 0 : -1;
}

static int arm_runtime_failure(uint32_t kind, uint32_t match) {
    return (int64_t)sys_rpc(g_backend.system, SYSTEM_RPC_VM_FAILURE_ARM,
                            kind, match) == 0 ? 0 : -1;
}

static int failure_consumed_and_memory_unchanged(const uint64_t before[4]) {
    uint64_t after[4];
    return sys_rpc(g_backend.system, SYSTEM_RPC_VM_FAILURE_STATE, 0, 0) == 0
        && read_memory_state(after) == 0
        && after[0] == before[0] && after[2] == before[2];
}

static int expect_resource_failure(uint32_t handle, uint32_t method,
                                   const void* request, size_t size,
                                   uint32_t fail_on_match) {
    uint64_t before[4];
    if (read_memory_state(before) < 0
        || arm_runtime_failure(VM_FAILURE_RESOURCE, fail_on_match) < 0) {
        return -1;
    }
    NevaStatus status = (NevaStatus)(int64_t)sys_rpc(
        handle, method, (uint64_t)(uintptr_t)request, size);
    return status == NEVA_STATUS_NO_MEMORY
        && failure_consumed_and_memory_unchanged(before) ? 0 : -1;
}

static int verify_device_allocation_failures(void) {
    if (arm_runtime_failure(VM_FAILURE_RESOURCE, 1) < 0) return 1;
    uint64_t before[4];
    if (read_memory_state(before) < 0) return -1;
    uint32_t failed_device = 0;
    uint32_t failed_reset = 0;
    uint32_t failed_catalog = 0;
    uint16_t failed_count = 0;
    if (open_scratch_device(&failed_device, &failed_reset,
                            &failed_catalog, &failed_count) == 0
        || !failure_consumed_and_memory_unchanged(before)) {
        if (failed_device) (void)sys_handle_close(failed_device);
        return -1;
    }

    uint32_t device = 0;
    uint32_t reset_generation = 0;
    uint32_t catalog_generation = 0;
    uint16_t catalog_count = 0;
    if (open_scratch_device(&device, &reset_generation,
                            &catalog_generation, &catalog_count) < 0) {
        return -1;
    }
    NevaDeviceResourceOpenV1 resource = {
        .magic = NEVA_DEVICE_RESOURCE_OPEN_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(resource),
        .expected_reset_generation = reset_generation,
        .requested_rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
            | HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT,
    };
    NevaDmaDomainCreateV1 create = {
        .magic = NEVA_DMA_DOMAIN_CREATE_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(create),
        .mode_ceiling = NEVA_DMA_BOUNCE,
        .maximum_buffers = 1,
        .maximum_bytes = 4096,
    };
    for (uint32_t match = 1; match <= 2; match++) {
        if (expect_resource_failure(device, DEVICE_RPC_OPEN_IRQ,
                                    &resource, sizeof(resource), match) < 0
            || expect_resource_failure(device, DEVICE_RPC_OPEN_MMIO,
                                       &resource, sizeof(resource), match) < 0
            || expect_resource_failure(device, DEVICE_RPC_OPEN_DMA_DOMAIN,
                                       &create, sizeof(create), match) < 0) {
            (void)sys_handle_close(device);
            return -1;
        }
    }

    int64_t mmio = (int64_t)sys_rpc(
        device, DEVICE_RPC_OPEN_MMIO,
        (uint64_t)(uintptr_t)&resource, sizeof(resource));
    NevaMmioMapV1 map = {
        .magic = NEVA_MMIO_MAP_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(map),
        .length = 0x200,
        .flags = NEVA_MMIO_FLAG_READ,
    };
    for (uint32_t kind = VM_FAILURE_METADATA;
         kind <= VM_FAILURE_PAGE_TABLE; kind += 2U) {
        if (mmio <= 0 || read_memory_state(before) < 0
            || arm_runtime_failure(kind, 1) < 0
            || (NevaStatus)(int64_t)sys_rpc(
                   (uint32_t)mmio, MMIO_RPC_MAP,
                   (uint64_t)(uintptr_t)&map, sizeof(map))
                   != NEVA_STATUS_NO_MEMORY
            || !failure_consumed_and_memory_unchanged(before)) {
            if (mmio > 0) (void)sys_handle_close((uint32_t)mmio);
            (void)sys_handle_close(device);
            return -1;
        }
    }

    int64_t domain = (int64_t)sys_rpc(
        device, DEVICE_RPC_OPEN_DMA_DOMAIN,
        (uint64_t)(uintptr_t)&create, sizeof(create));
    NevaDmaAllocateV1 allocate = {
        .magic = NEVA_DMA_ALLOC_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(allocate),
        .byte_length = 4096,
        .alignment = 4096,
        .flags = NEVA_DMA_FLAGS_MASK,
    };
    for (uint32_t match = 1; match <= 2; match++) {
        if (domain <= 0
            || expect_resource_failure(
                   (uint32_t)domain, DMA_DOMAIN_RPC_ALLOCATE,
                   &allocate, sizeof(allocate), match) < 0) {
            if (domain > 0) (void)sys_handle_close((uint32_t)domain);
            if (mmio > 0) (void)sys_handle_close((uint32_t)mmio);
            (void)sys_handle_close(device);
            return -1;
        }
        NevaDmaDomainInfoV1 info;
        if ((NevaStatus)(int64_t)sys_rpc(
                (uint32_t)domain, DMA_DOMAIN_RPC_QUERY,
                (uint64_t)(uintptr_t)&info, sizeof(info)) != NEVA_STATUS_OK
            || info.buffer_count != 0 || info.charged_bytes != 0) {
            (void)sys_handle_close((uint32_t)domain);
            (void)sys_handle_close((uint32_t)mmio);
            (void)sys_handle_close(device);
            return -1;
        }
    }
    (void)sys_handle_close((uint32_t)domain);
    (void)sys_handle_close((uint32_t)mmio);
    (void)sys_handle_close(device);
    neva_println("B4_RESOURCE_FAILURE_MATRIX: exact rollback PASS");
    return 0;
}

static int verify_block_reset_restart(void) {
    int blockd = init_manifest_find_unit(&g_manifest, "blockd.service");
    int block_client = init_manifest_find_unit(
        &g_manifest, "block-client.service");
    int vfs_client = init_manifest_find_unit(&g_manifest, "vfs-client.service");
    uint64_t deadline = now_ms() + 10000U;
    if (blockd < 0 || wait_unit_stopped(block_client, deadline) < 0
        || wait_unit_stopped(vfs_client, deadline) < 0) {
        return -1;
    }
    int failure_matrix = verify_device_allocation_failures();
    if (failure_matrix < 0) return -2;
    NevaBlockQueueStatsV1 stats;
    if (sys_service_call(
            g_backend.block_volume[0], BLOCK_VOLUME_RPC_QUEUE_STATS,
            (uint64_t)(uintptr_t)&stats, 0, 0, sizeof(stats),
            NEVA_DEADLINE_INFINITE).status != NEVA_STATUS_OK
        || stats.magic != NEVA_BLOCK_QUEUE_STATS_MAGIC
        || stats.active_queues != 0 || stats.inflight_requests != 0
        || stats.charged_bytes != 0 || stats.reclaimed_queues == 0) {
        return -3;
    }
    neva_println("B4_CALLER_DEATH_RECLAIM: exact charges PASS");
    // First prove plain driver death retires the old IRQ owner and permits a
    // fresh supervised domain to bind the same typed resource.
    if (terminate_and_restart(blockd) < 0) return -4;

    uint32_t device = 0;
    uint32_t reset_generation = 0;
    uint32_t catalog_generation = 0;
    uint16_t catalog_count = 0;
    if (open_scratch_device(&device, &reset_generation,
                            &catalog_generation, &catalog_count) < 0) {
        return -4;
    }
    NevaDeviceResourceOpenV1 open_resource = {
        .magic = NEVA_DEVICE_RESOURCE_OPEN_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(open_resource),
        .expected_reset_generation = reset_generation,
        .requested_rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC
            | HANDLE_RIGHT_INSPECT,
    };
    int64_t irq = (int64_t)sys_rpc(
        device, DEVICE_RPC_OPEN_IRQ,
        (uint64_t)(uintptr_t)&open_resource, sizeof(open_resource));
    int64_t mmio = (int64_t)sys_rpc(
        device, DEVICE_RPC_OPEN_MMIO,
        (uint64_t)(uintptr_t)&open_resource, sizeof(open_resource));
    NevaDmaDomainCreateV1 create_domain = {
        .magic = NEVA_DMA_DOMAIN_CREATE_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(create_domain),
        .mode_ceiling = NEVA_DMA_BOUNCE,
        .maximum_buffers = 1,
        .maximum_bytes = 4096,
    };
    int64_t domain = (int64_t)sys_rpc(
        device, DEVICE_RPC_OPEN_DMA_DOMAIN,
        (uint64_t)(uintptr_t)&create_domain, sizeof(create_domain));
    NevaDmaAllocateV1 allocate = {
        .magic = NEVA_DMA_ALLOC_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(allocate),
        .byte_length = 4096,
        .alignment = 4096,
        .flags = NEVA_DMA_FLAGS_MASK,
    };
    int64_t buffer = domain > 0 ? (int64_t)sys_rpc(
        (uint32_t)domain, DMA_DOMAIN_RPC_ALLOCATE,
        (uint64_t)(uintptr_t)&allocate, sizeof(allocate)) : -1;
    if (irq <= 0 || mmio <= 0 || domain <= 0 || buffer <= 0) {
        if (buffer > 0) (void)sys_handle_close((uint32_t)buffer);
        if (domain > 0) (void)sys_handle_close((uint32_t)domain);
        if (mmio > 0) (void)sys_handle_close((uint32_t)mmio);
        if (irq > 0) (void)sys_handle_close((uint32_t)irq);
        (void)sys_handle_close(device);
        return -5;
    }

    uint32_t generation = g_supervisor.units[blockd].generation;
    NevaBlockFlushV1 flush = {
        .magic = NEVA_BLOCK_FLUSH_MAGIC,
        .version = NEVA_BLOCK_ABI_VERSION,
        .size = sizeof(flush),
        .expected_volume_generation = reset_generation,
    };
    deadline = now_ms() + 10000U;
    int64_t slot = sys_service_async_call(
        g_backend.block_volume[0], BLOCK_VOLUME_RPC_FLUSH,
        (uint64_t)(uintptr_t)&flush, 0, 0, sizeof(flush),
        deadline * 1000000ULL);
    if (slot < 0) return -6;
    // Blockd acknowledges admission before its bounded hold. Reset while the
    // operation is active so the terminal result exercises the real race.
    sys_sleep(20);
    NevaDeviceResetV1 reset = {
        .magic = NEVA_DEVICE_RESET_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(reset),
        .expected_reset_generation = reset_generation,
    };
    int64_t next_generation = (int64_t)sys_rpc(
        device, DEVICE_RPC_RESET, (uint64_t)(uintptr_t)&reset, sizeof(reset));
    NevaIrqInfoV1 irq_info;
    NevaMmioInfoV1 mmio_info;
    NevaDmaDomainInfoV1 domain_info;
    NevaDmaBufferInfoV1 buffer_info;
    int stale = next_generation > (int64_t)reset_generation
        && (NevaStatus)(int64_t)sys_rpc(
               (uint32_t)irq, IRQ_RPC_QUERY,
               (uint64_t)(uintptr_t)&irq_info, sizeof(irq_info))
               == NEVA_STATUS_STALE
        && (NevaStatus)(int64_t)sys_rpc(
               (uint32_t)mmio, MMIO_RPC_QUERY,
               (uint64_t)(uintptr_t)&mmio_info, sizeof(mmio_info))
               == NEVA_STATUS_STALE
        && (NevaStatus)(int64_t)sys_rpc(
               (uint32_t)domain, DMA_DOMAIN_RPC_QUERY,
               (uint64_t)(uintptr_t)&domain_info, sizeof(domain_info))
               == NEVA_STATUS_STALE
        && (NevaStatus)(int64_t)sys_rpc(
               (uint32_t)buffer, DMA_BUFFER_RPC_QUERY,
               (uint64_t)(uintptr_t)&buffer_info, sizeof(buffer_info))
               == NEVA_STATUS_STALE;
    (void)sys_handle_close((uint32_t)buffer);
    (void)sys_handle_close((uint32_t)domain);
    (void)sys_handle_close((uint32_t)mmio);
    (void)sys_handle_close((uint32_t)irq);
    (void)sys_handle_close(device);
    if (!stale) return -7;

    NevaServiceResult failed = sys_service_wait(
        (uint64_t)slot, deadline * 1000000ULL);
    if (failed.status != NEVA_STATUS_OK
        || (NevaStatus)(int64_t)failed.value != NEVA_STATUS_PEER_RESTARTED
        || wait_unit_restarted(blockd, generation, deadline) < 0) {
        return -8;
    }
    NevaBlockVolumeInfoV1 volume;
    if (sys_service_call(
            g_backend.block_volume[0], BLOCK_VOLUME_RPC_QUERY,
            (uint64_t)(uintptr_t)&volume, 0, 0, sizeof(volume),
            NEVA_DEADLINE_INFINITE).status != NEVA_STATUS_OK
        || volume.magic != NEVA_BLOCK_VOLUME_MAGIC
        || volume.generation != (uint32_t)next_generation) {
        return -9;
    }
    if (read_namespace_path("nevfs/test.txt", "Hello from Neva!") < 0) {
        return -10;
    }

    device = 0;
    reset_generation = 0;
    if (open_scratch_device(&device, &reset_generation,
                            &catalog_generation, &catalog_count) < 0) {
        return -11;
    }
    NevaDeviceRemoveV1 remove = {
        .magic = NEVA_DEVICE_REMOVE_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(remove),
        .expected_reset_generation = reset_generation,
        .expected_catalog_generation = catalog_generation,
    };
    int64_t removed_generation = (int64_t)sys_rpc(
        device, DEVICE_RPC_REMOVE, (uint64_t)(uintptr_t)&remove,
        sizeof(remove));
    NevaDeviceCatalogInfoV1 after_remove;
    NevaDeviceInfoV1 removed_info;
    int removal_valid = removed_generation > (int64_t)catalog_generation
        && (NevaStatus)(int64_t)sys_rpc(
               device, DEVICE_RPC_QUERY,
               (uint64_t)(uintptr_t)&removed_info, sizeof(removed_info))
               == NEVA_STATUS_PEER_CLOSED
        && (NevaStatus)(int64_t)sys_rpc(
               g_backend.devices, DEVICE_CATALOG_RPC_QUERY,
               (uint64_t)(uintptr_t)&after_remove, sizeof(after_remove))
               == NEVA_STATUS_OK
        && after_remove.generation == (uint32_t)removed_generation
        && after_remove.device_count + 1U == catalog_count;
    (void)sys_handle_close(device);
    if (!removal_valid) return -12;
    neva_println("B4_DEVICE_REMOVAL: catalog/resources stale PASS");
    return 0;
}

static int verify_filesystem_restarts(void) {
    int provider = init_manifest_find_unit(&g_manifest, "nevfsfs.service");
    int vfsd = init_manifest_find_unit(&g_manifest, "vfsd.service");
    if (provider < 0 || !g_backend.activation_remote[provider]
        || sys_service_call(
               g_backend.activation_remote[provider],
               MOUNT_PROVIDER_RPC_PREPARE_UNMOUNT,
               0, 0, 0, 0, NEVA_DEADLINE_INFINITE).status != NEVA_STATUS_OK) {
        return -1;
    }
    if (terminate_and_restart(provider) < 0
        || read_namespace_path("nevfs/test.txt", "Hello from Neva!") < 0
        || read_namespace_path("nevfs/state.link", "A0 durable state\n") < 0
        || read_namespace_path_at(
               "nevfs/state.link", USER_PAGE_SIZE, "A1") < 0) {
        return -2;
    }
    if (terminate_and_restart(vfsd) < 0
        || read_namespace_path("nevfs/test.txt", "Hello from Neva!") < 0
        || read_namespace_path("nevfs/state.link", "A0 durable state\n") < 0
        || read_namespace_path_at(
               "nevfs/state.link", USER_PAGE_SIZE, "A1") < 0) {
        return -3;
    }
    return 0;
}

static int verify_b7_driver_restarts(void) {
    int netd = init_manifest_find_unit(&g_manifest, "netd.service");
    int tcpip = init_manifest_find_unit(&g_manifest, "tcpip.service");
    int compositor = init_manifest_find_unit(
        &g_manifest, "compositor.service");
    if (netd < 0 || tcpip < 0 || compositor < 0) return -1;
    if (terminate_and_restart(netd) < 0) return -2;
    // The stable driver port survives netd death, while the old shared mapping
    // is retired with its owner. Restarting tcpipd reconstructs both handles
    // and proves that no stale ring becomes ambient authority.
    if (terminate_and_restart(tcpip) < 0) return -3;
    if (terminate_and_restart(compositor) < 0) return -4;
    return 0;
}

static int verify_tty_restart(void) {
    int ttyd = init_manifest_find_unit(&g_manifest, "ttyd.service");
    if (ttyd < 0 || !g_backend.activation_remote[ttyd]) return -1;
    uint64_t deadline = now_ms() + 5000U;
    int foreground = 0;
    while (!foreground && now_ms() < deadline) {
        NevaServiceResult opened = sys_service_call(
            g_backend.activation_remote[ttyd], TTY_CONTROLLER_RPC_OPEN_UART,
            0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
        NevaServiceResult query = opened.handle ? sys_service_call(
            opened.handle, PTY_SLAVE_RPC_QUERY,
            0, 0, 0, 0, NEVA_DEADLINE_INFINITE)
            : (NevaServiceResult){ .status = NEVA_STATUS_BAD_HANDLE };
        if (opened.handle) (void)sys_handle_close(opened.handle);
        foreground = query.status > 0
            && ((uint64_t)query.status & NEVA_TTY_STATE_FOREGROUND) != 0;
        if (!foreground) sys_sleep(1);
    }
    if (!foreground || terminate_and_restart(ttyd) < 0) return -1;
    deadline = now_ms() + 5000U;
    foreground = 0;
    while (!foreground && now_ms() < deadline) {
        NevaServiceResult opened = sys_service_call(
            g_backend.activation_remote[ttyd], TTY_CONTROLLER_RPC_OPEN_UART,
            0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
        NevaServiceResult query = opened.handle ? sys_service_call(
            opened.handle, PTY_SLAVE_RPC_QUERY,
            0, 0, 0, 0, NEVA_DEADLINE_INFINITE)
            : (NevaServiceResult){ .status = NEVA_STATUS_BAD_HANDLE };
        if (opened.handle) (void)sys_handle_close(opened.handle);
        foreground = query.status > 0
            && ((uint64_t)query.status & NEVA_TTY_STATE_FOREGROUND) != 0;
        if (!foreground) sys_sleep(1);
    }
    if (!foreground) return -1;
    neva_println("C8_TTY_RESTART: foreground authority restored PASS");
    return 0;
}

static int run_vm_failure_service(void) {
    if ((int64_t)sys_rpc(
            g_backend.system, SYSTEM_RPC_VM_FAILURE_STATE, 0, 0) < 0) {
        return 1;
    }
    int unit = init_manifest_find_unit(&g_manifest, "vm-failure.service");
    if (unit < 0) return -1;
    sys_sleep(100);
    if (init_supervisor_start(
            &g_supervisor, "vm-failure.service", now_ms()) != INIT_STATUS_OK
        || wait_unit_stopped(unit, now_ms() + 30000U) < 0
        || g_supervisor.units[unit].result != INIT_RESULT_SUCCESS) {
        return -1;
    }
    return 0;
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
    if (!NEVA_SILT_MINIMAL && !NEVA_USB_SERVICE) {
        int restart_check = verify_activation_restart();
        if (restart_check < 0) {
            neva_println("B3_ACTIVATION_RESTART: FAIL");
            neva_print("B3_ACTIVATION_RESTART: stage=");
            neva_print_int((uint64_t)(-restart_check));
            neva_putc('\n');
            sys_exit(1);
        }
        neva_println("B3_ACTIVATION_RESTART: PASS");
        int block_restart = verify_block_reset_restart();
        if (block_restart < 0) {
            neva_print("B4_RESET_RESTART: FAIL stage=");
            neva_print_int((uint64_t)(-block_restart));
            neva_putc('\n');
            sys_exit(1);
        }
        neva_println("B4_RESET_RESTART: stale/inflight/rebind PASS");
        neva_println("B5_BLOCK_RESTART_RECOVERY: namespace/data PASS");
        int filesystem_restart = verify_filesystem_restarts();
        if (filesystem_restart < 0) {
            neva_print("B5_PROVIDER_RESTART: FAIL stage=");
            neva_print_int((uint64_t)(-filesystem_restart));
            neva_putc('\n');
            sys_exit(1);
        }
        neva_println("B5_PROVIDER_RESTART: provider/vfsd/data PASS");
        if (verify_empty_namespace_restart() < 0) {
            neva_println("B6_EMPTY_NAMESPACE_RESTART: FAIL");
            sys_exit(1);
        }
        neva_println("B6_EMPTY_NAMESPACE_RESTART: stable deny PASS");
        if (verify_system_ro_namespace_restart() < 0) {
            neva_println("B6_SYSTEM_RO_NAMESPACE_RESTART: FAIL");
            sys_exit(1);
        }
        neva_println("B6_SYSTEM_RO_NAMESPACE_RESTART: stable read-only PASS");
        if (verify_account_namespace_restart() < 0) {
            neva_println("B6_AUTH_ACCOUNT_VIEW_RESTART: FAIL");
            sys_exit(1);
        }
        neva_println("B6_AUTH_ACCOUNT_VIEW_RESTART: stable isolation PASS");
        if (verify_auth_account_consumer() < 0) {
            neva_println("B6_AUTH_ACCOUNT_CONSUMER: FAIL");
            sys_exit(1);
        }
        int b7_restart = verify_b7_driver_restarts();
        if (b7_restart < 0) {
            neva_print("B7_DRIVER_RESTART: FAIL stage=");
            neva_print_int((uint64_t)(-b7_restart));
            neva_putc('\n');
            sys_exit(1);
        }
        neva_println("B7_DRIVER_RESTART: reset/ring/consumer PASS");
        if (verify_tty_restart() < 0) {
            neva_println("C8_TTY_RESTART: FAIL");
            sys_exit(1);
        }
        if (run_vm_failure_service() < 0) {
            neva_println("VM_FAILURE_TEST: service transaction FAIL");
            sys_exit(1);
        }
        neva_println("B3_INITD_READY: PASS");
    } else if (NEVA_USB_SERVICE) {
        neva_println("USB_SERVICE_INITD_READY");
    } else {
        neva_println(NEVA_SILT_SD ? "SILT_SD_SERVICES_READY: persistent NevFS and UART session"
                                  : "SILT_RAM_SERVICES_READY: volatile NevFS and UART session");
    }
    if (sys_event_signal(g_backend.boot_ready, 1) != NEVA_STATUS_OK) sys_exit(1);
    while (1) {
        uint64_t current = now_ms();
        initd_capability_poll_controls(&g_backend, &g_supervisor, current);
        initd_capability_poll_processes(&g_backend, &g_supervisor, current);
        (void)init_supervisor_step(&g_supervisor, current);
        sys_sleep(1);
    }
}
