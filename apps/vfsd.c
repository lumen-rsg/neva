#include "libneva.h"

#include "filesystem_service.h"
#include "initd/manifest.h"

#define INITD_CONTROL_READY 1U
#define VFSD_NAMESPACE_ID 1ULL
#define VFSD_MOUNT_MAX 5U
#define VFSD_COMPONENT_MAX 16U
#define VFSD_SYNTH_DEV_NULL 0xD001ULL
#define VFSD_SYNTH_PROC_SELF 0xE001ULL
#define VFSD_MANIFEST_BUFFER_SIZE (128U * 1024U)
#define VFSD_TMP_DIRECTORY_BASE 0x100001000ULL
#define VFSD_TMP_FILE_BASE 0x100001100ULL
#define VFSD_TMP_DATA_MAX 1024U
#define VFSD_TMP_SLOTS 2U
#define VFSD_SYSTEM_RO_RIGHTS \
    (HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_ENUMERATE | HANDLE_RIGHT_READ_DATA \
     | HANDLE_RIGHT_EXECUTE_MAP | HANDLE_RIGHT_METADATA_READ)
#define VFSD_SYSTEM_RO_REQUEST_RIGHTS \
    (VFSD_SYSTEM_RO_RIGHTS | HANDLE_RIGHT_RPC | HANDLE_RIGHT_TRANSFER \
     | HANDLE_RIGHT_INSPECT)
#define VFSD_ACCOUNT_RO_RIGHTS \
    (HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_ENUMERATE | HANDLE_RIGHT_READ_DATA \
     | HANDLE_RIGHT_METADATA_READ)
#define VFSD_ACCOUNT_RO_REQUEST_RIGHTS \
    (VFSD_ACCOUNT_RO_RIGHTS | HANDLE_RIGHT_RPC | HANDLE_RIGHT_TRANSFER \
     | HANDLE_RIGHT_INSPECT)
#define VFSD_WRITABLE_RIGHTS \
    (HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_ENUMERATE | HANDLE_RIGHT_READ_DATA \
     | HANDLE_RIGHT_WRITE_DATA | HANDLE_RIGHT_CREATE | HANDLE_RIGHT_REMOVE \
     | HANDLE_RIGHT_RENAME_LINK | HANDLE_RIGHT_METADATA_READ \
     | HANDLE_RIGHT_METADATA_WRITE)
#define VFSD_REQUEST_META_RIGHTS \
    (HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC \
     | HANDLE_RIGHT_TRANSFER | HANDLE_RIGHT_INSPECT)
#define VFSD_NAMESPACE_RIGHTS_MASK \
    (HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_ENUMERATE | HANDLE_RIGHT_READ_DATA \
     | HANDLE_RIGHT_WRITE_DATA | HANDLE_RIGHT_CREATE | HANDLE_RIGHT_REMOVE \
     | HANDLE_RIGHT_RENAME_LINK | HANDLE_RIGHT_EXECUTE_MAP \
     | HANDLE_RIGHT_METADATA_READ | HANDLE_RIGHT_METADATA_WRITE \
     | HANDLE_RIGHT_MOUNT_ADMIN)

typedef struct {
    const char* name;
    uint16_t name_length;
    uint32_t provider;
    uint64_t provider_id;
    uint64_t root_object_id;
    uint8_t synthetic;
} VfsMount;

typedef struct {
    const uint8_t* bytes;
    uint16_t length;
} VfsComponent;

typedef struct {
    uint8_t present;
    uint8_t name_length;
    uint16_t data_length;
    uint16_t mode;
    uint32_t generation;
    char name[NEVA_FS_COMPONENT_MAX];
    uint8_t data[VFSD_TMP_DATA_MAX];
} VfsPrivateTmp;

static VfsMount g_mounts[VFSD_MOUNT_MAX];
static uint32_t g_activation;
static uint64_t g_account_root_object_id;
static uint8_t g_manifest_bytes[VFSD_MANIFEST_BUFFER_SIZE];
static InitManifest g_manifest;
static VfsPrivateTmp g_private_tmp[INITD_MAX_UNITS][VFSD_TMP_SLOTS];

static int unit_namespace_id(uint64_t object_id) {
    return object_id > NEVA_NAMESPACE_UNIT_VIEW_BASE
        && object_id <= NEVA_NAMESPACE_UNIT_VIEW_BASE
                            + NEVA_NAMESPACE_UNIT_VIEW_COUNT;
}

static uint16_t namespace_unit(uint64_t object_id) {
    return (uint16_t)(object_id - NEVA_NAMESPACE_UNIT_VIEW_BASE - 1U);
}

static int empty_namespace_id(uint64_t object_id) {
    return object_id > NEVA_NAMESPACE_EMPTY_VIEW_BASE
        && object_id <= NEVA_NAMESPACE_EMPTY_VIEW_BASE
                            + NEVA_NAMESPACE_EMPTY_VIEW_COUNT;
}

static int system_ro_namespace_id(uint64_t object_id) {
    return object_id > NEVA_NAMESPACE_SYSTEM_RO_VIEW_BASE
        && object_id <= NEVA_NAMESPACE_SYSTEM_RO_VIEW_BASE
                            + NEVA_NAMESPACE_SYSTEM_RO_VIEW_COUNT;
}

static int account_ro_namespace_id(uint64_t object_id) {
    return object_id > NEVA_NAMESPACE_ACCOUNT_RO_VIEW_BASE
        && object_id <= NEVA_NAMESPACE_ACCOUNT_RO_VIEW_BASE
                            + NEVA_NAMESPACE_ACCOUNT_RO_VIEW_COUNT;
}

static int bytes_equal(const uint8_t* bytes, const char* text, size_t length) {
    for (size_t i = 0; i < length; i++) {
        if (bytes[i] != (uint8_t)text[i]) return 0;
    }
    return 1;
}

static uint32_t startup_handle(const char* name, uint32_t type) {
    NevaStartupHandleV1 record;
    if (neva_startup_find(name, &record) != NEVA_STATUS_OK
        || (type != 0 && record.object_type != type)) {
        return NEVA_INVALID_HANDLE;
    }
    return record.handle;
}

static int read_manifest(void) {
    uint32_t bundle = startup_handle("bundle", NEVA_OBJECT_TYPE_BOOT_BUNDLE);
    uint32_t file = bundle ? (uint32_t)sys_rpc(
        bundle, BOOT_BUNDLE_RPC_OPEN_MANIFEST,
        (uint64_t)(uintptr_t)"manifest.base", 13) : 0;
    if (!file) return -1;
    uint64_t size = sys_rpc(file, FILE_RPC_SIZE, 0, 0);
    if (size == 0 || size > sizeof(g_manifest_bytes)) {
        (void)sys_handle_close(file);
        return -1;
    }
    size_t offset = 0;
    while (offset < size) {
        size_t chunk = size - offset > FILE_RPC_IO_MAX
            ? FILE_RPC_IO_MAX : size - offset;
        uint64_t count = sys_rpc(
            file, FILE_RPC_READ,
            (uint64_t)(uintptr_t)(g_manifest_bytes + offset), chunk);
        if (count == 0 || count == (uint64_t)-1 || count > chunk) {
            (void)sys_handle_close(file);
            return -1;
        }
        offset += count;
    }
    (void)sys_handle_close(file);
    return init_manifest_parse(g_manifest_bytes, offset, &g_manifest)
            == INIT_STATUS_OK
        ? 0 : -1;
}

static int notify_ready(void) {
    uint32_t control = startup_handle("control", NEVA_OBJECT_TYPE_REMOTE_OBJECT);
    const NevaStartupInfoV1* startup =
        (const NevaStartupInfoV1*)(uintptr_t)USER_STARTUP_INFO_BASE;
    if (!control) return 0;
    return sys_service_call(
        control, INITD_CONTROL_READY, startup->unit_id,
        startup->instance_generation, 0, 0, NEVA_DEADLINE_INFINITE).status
        == NEVA_STATUS_OK;
}

static uint32_t mint_object(uint32_t type, uint64_t interface_id,
                            uint64_t object_id, uint32_t methods) {
    NevaRemoteMintV2 mint = {
        .magic = NEVA_REMOTE_MINT_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(mint),
        .rights = methods,
        .object_type = type,
        .interface_id = interface_id,
        .object_id = object_id,
    };
    int64_t handle = (int64_t)sys_rpc(
        g_activation, SERVICE_PORT_RPC_MINT_REMOTE_V2,
        (uint64_t)(uintptr_t)&mint, sizeof(mint));
    return handle > 0 && handle <= UINT32_MAX ? (uint32_t)handle : 0;
}

static int provider_probe(VfsMount* mount) {
    NevaRemoteObjectInfoV2 remote;
    NevaMountProviderInfoV1 info;
    NevaMountHealthV1 health;
    if ((NevaStatus)(int64_t)sys_rpc(
            mount->provider, REMOTE_OBJECT_RPC_QUERY,
            (uint64_t)(uintptr_t)&remote, sizeof(remote)) != NEVA_STATUS_OK
        || remote.interface_id != NEVA_MOUNT_PROVIDER_INTERFACE_ID
        || sys_service_call(
               mount->provider, MOUNT_PROVIDER_RPC_QUERY,
               (uint64_t)(uintptr_t)&info, 0, 0, sizeof(info),
               NEVA_DEADLINE_INFINITE).status != NEVA_STATUS_OK
        || info.magic != NEVA_MOUNT_PROVIDER_MAGIC
        || sys_service_call(
               mount->provider, MOUNT_PROVIDER_RPC_HEALTH,
               (uint64_t)(uintptr_t)&health, 0, 0, sizeof(health),
               NEVA_DEADLINE_INFINITE).status != NEVA_STATUS_OK
        || health.state != NEVA_MOUNT_HEALTH_READY) {
        return -1;
    }
    mount->provider_id = remote.object_id;
    mount->root_object_id = info.root_object_id;
    return 0;
}

static int split_path(const NevaFsResolveV1* request, uint32_t payload_length,
                      VfsComponent components[VFSD_COMPONENT_MAX],
                      uint32_t* component_count) {
    if (request->magic != NEVA_RESOLVE_MAGIC
        || request->version != NEVA_FILESYSTEM_ABI_VERSION
        || request->size != sizeof(*request)
        || request->path_offset != sizeof(*request)
        || request->path_length == 0
        || request->path_length > NEVA_FS_PATH_MAX
        || payload_length != sizeof(*request) + request->path_length
        || request->start_handle != 0 || request->open_flags != 0
        || request->expected_namespace_generation != 1
        || (request->resolve_flags & ~NEVA_RESOLVE_FLAGS_MASK) != 0
        || (request->open_flags & ~NEVA_OPEN_FLAGS_MASK) != 0) {
        return -1;
    }
    const uint8_t* path = (const uint8_t*)request + request->path_offset;
    if (path[0] == '/' && (request->resolve_flags & NEVA_RESOLVE_FLAG_BENEATH)) {
        return -1;
    }
    uint32_t count = 0;
    uint16_t cursor = 0;
    while (cursor < request->path_length) {
        while (cursor < request->path_length && path[cursor] == '/') cursor++;
        if (cursor == request->path_length) break;
        uint16_t start = cursor;
        while (cursor < request->path_length && path[cursor] != '/') {
            if (path[cursor] < 0x20U || path[cursor] > 0x7EU
                || path[cursor] == '\\') return -1;
            cursor++;
        }
        uint16_t length = cursor - start;
        if (length == 1 && path[start] == '.') continue;
        if (length == 2 && path[start] == '.' && path[start + 1] == '.') {
            return -1;
        }
        if (length > NEVA_FS_COMPONENT_MAX || count == VFSD_COMPONENT_MAX) {
            return -1;
        }
        components[count++] = (VfsComponent){
            .bytes = path + start,
            .length = length,
        };
    }
    *component_count = count;
    return count == 0 ? -1 : 0;
}

static int split_manifest_path(InitStringRef reference,
                               VfsComponent components[VFSD_COMPONENT_MAX],
                               uint32_t* component_count) {
    const char* path = init_manifest_string(&g_manifest, reference);
    if (!path || path[0] != '/') return -1;
    uint32_t count = 0;
    uint16_t cursor = 1;
    while (cursor < reference.length) {
        uint16_t start = cursor;
        while (cursor < reference.length && path[cursor] != '/') cursor++;
        if (cursor == start || count == VFSD_COMPONENT_MAX) return -1;
        components[count++] = (VfsComponent){
            .bytes = (const uint8_t*)path + start,
            .length = cursor - start,
        };
        cursor++;
    }
    *component_count = count;
    return 0;
}

static int component_equal(const VfsComponent* left,
                           const VfsComponent* right) {
    return left->length == right->length
        && bytes_equal(left->bytes, (const char*)right->bytes, left->length);
}

static const InitFsRule* matching_rule(
        uint16_t unit, const VfsComponent path[VFSD_COMPONENT_MAX],
        uint32_t count, uint32_t* target_count) {
    const InitFsRule* best = NULL;
    *target_count = 0;
    for (uint16_t index = 0; index < g_manifest.fs_rule_count; index++) {
        const InitFsRule* rule = &g_manifest.fs_rules[index];
        if (rule->unit != unit) continue;
        VfsComponent target[VFSD_COMPONENT_MAX];
        uint32_t candidate_count = 0;
        if (split_manifest_path(rule->target, target, &candidate_count) < 0
            || candidate_count == 0 || candidate_count > count
            || candidate_count <= *target_count) {
            continue;
        }
        int matches = 1;
        for (uint32_t part = 0; part < candidate_count; part++) {
            if (!component_equal(&path[part], &target[part])) matches = 0;
        }
        if (matches) {
            best = rule;
            *target_count = candidate_count;
        }
    }
    return best;
}

static uint32_t private_tmp_file_methods(uint32_t rights) {
    uint32_t methods = 0;
    if ((rights & HANDLE_RIGHT_METADATA_READ) != 0) {
        methods |= 1U << (REMOTE_FILE_RPC_QUERY - 1U);
    }
    if ((rights & HANDLE_RIGHT_READ_DATA) != 0) {
        methods |= 1U << (REMOTE_FILE_RPC_READ_AT - 1U);
    }
    if ((rights & HANDLE_RIGHT_WRITE_DATA) != 0) {
        methods |= (1U << (REMOTE_FILE_RPC_WRITE_AT - 1U))
            | (1U << (REMOTE_FILE_RPC_RESIZE - 1U))
            | (1U << (REMOTE_FILE_RPC_SYNC - 1U));
    }
    if ((rights & HANDLE_RIGHT_METADATA_WRITE) != 0) {
        methods |= 1U << (REMOTE_FILE_RPC_SET_METADATA - 1U);
    }
    return methods;
}

static VfsMount* find_mount(const VfsComponent* component) {
    for (uint32_t i = 0; i < VFSD_MOUNT_MAX; i++) {
        if (component->length == g_mounts[i].name_length
            && bytes_equal(component->bytes, g_mounts[i].name,
                           component->length)) return &g_mounts[i];
    }
    return NULL;
}

static NevaStatus provider_lookup(uint32_t directory,
                                  const VfsComponent* component,
                                  uint32_t requested_rights,
                                  uint32_t* result_handle) {
    uint8_t payload[sizeof(NevaFsResolveV1) + NEVA_FS_COMPONENT_MAX] = { 0 };
    NevaFsResolveV1* lookup = (NevaFsResolveV1*)payload;
    *lookup = (NevaFsResolveV1){
        .magic = NEVA_RESOLVE_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(*lookup),
        .path_offset = sizeof(*lookup),
        .path_length = component->length,
        .requested_rights = requested_rights,
    };
    memcpy(payload + sizeof(*lookup), component->bytes, component->length);
    NevaServiceResult result = sys_service_call(
        directory, DIRECTORY_RPC_LOOKUP, (uint64_t)(uintptr_t)payload,
        0, 0, sizeof(*lookup) + component->length, NEVA_DEADLINE_INFINITE);
    if (result.status != NEVA_STATUS_OK) return result.status;
    if (!result.handle) return NEVA_STATUS_BAD_STATE;
    *result_handle = result.handle;
    return NEVA_STATUS_OK;
}

static int probe_account_root(void) {
    static const uint8_t name[] = "etc";
    VfsComponent component = { .bytes = name, .length = sizeof(name) - 1U };
    NevaServiceResult opened = sys_service_call(
        g_mounts[2].provider, MOUNT_PROVIDER_RPC_OPEN_ROOT,
        0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
    uint32_t account = 0;
    NevaStatus status = opened.status == NEVA_STATUS_OK && opened.handle
        ? provider_lookup(
              opened.handle, &component,
              HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_ENUMERATE
                  | HANDLE_RIGHT_METADATA_READ,
              &account)
        : NEVA_STATUS_BAD_STATE;
    if (opened.handle) (void)sys_handle_close(opened.handle);
    NevaRemoteObjectInfoV2 remote;
    int valid = status == NEVA_STATUS_OK && account
        && (NevaStatus)(int64_t)sys_rpc(
               account, REMOTE_OBJECT_RPC_QUERY,
               (uint64_t)(uintptr_t)&remote, sizeof(remote)) == NEVA_STATUS_OK
        && remote.object_type == NEVA_OBJECT_TYPE_DIRECTORY
        && remote.interface_id == NEVA_DIRECTORY_INTERFACE_ID;
    if (valid) g_account_root_object_id = remote.object_id;
    if (account) (void)sys_handle_close(account);
    return valid ? 0 : -1;
}

static NevaStatus resolve_synthetic(const VfsMount* mount,
                                    const VfsComponent* component,
                                    uint32_t requested_rights,
                                    uint32_t* reply_handle) {
    uint64_t object_id = 0;
    uint32_t methods = 0;
    if ((requested_rights & HANDLE_RIGHT_METADATA_READ) != 0) {
        methods |= 1U << (REMOTE_FILE_RPC_QUERY - 1U);
    }
    if ((requested_rights & HANDLE_RIGHT_READ_DATA) != 0) {
        methods |= 1U << (REMOTE_FILE_RPC_READ_AT - 1U);
    }
    if (mount->synthetic == 1 && component->length == 4
        && bytes_equal(component->bytes, "null", 4)) {
        object_id = VFSD_SYNTH_DEV_NULL;
        if ((requested_rights & HANDLE_RIGHT_WRITE_DATA) != 0) {
            methods |= (1U << (REMOTE_FILE_RPC_WRITE_AT - 1U))
                | (1U << (REMOTE_FILE_RPC_SYNC - 1U));
        }
    } else if (mount->synthetic == 2 && component->length == 4
               && bytes_equal(component->bytes, "self", 4)) {
        object_id = VFSD_SYNTH_PROC_SELF;
    } else {
        return NEVA_STATUS_NOT_FOUND;
    }
    if (methods == 0) return NEVA_STATUS_ACCESS_DENIED;
    *reply_handle = mint_object(
        NEVA_OBJECT_TYPE_REMOTE_FILE, NEVA_FILE_INTERFACE_ID,
        object_id, methods);
    return *reply_handle ? NEVA_STATUS_OK : NEVA_STATUS_NO_MEMORY;
}

static NevaStatus resolve_provider_path(
        VfsMount* mount, const VfsComponent components[VFSD_COMPONENT_MAX],
        uint32_t first, uint32_t count, uint32_t requested_rights,
        uint32_t resolve_flags, uint32_t* reply_handle) {
    NevaServiceResult opened = sys_service_call(
        mount->provider, MOUNT_PROVIDER_RPC_OPEN_ROOT,
        0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
    if (opened.status != NEVA_STATUS_OK) return opened.status;
    if (!opened.handle) return NEVA_STATUS_BAD_STATE;
    uint32_t current = opened.handle;
    for (uint32_t i = first; i < count; i++) {
        uint32_t next = 0;
        uint32_t rights = i + 1U < count
            ? HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_ENUMERATE
                | HANDLE_RIGHT_METADATA_READ
            : requested_rights;
        NevaStatus status = provider_lookup(
            current, &components[i], rights, &next);
        (void)sys_handle_close(current);
        if (status != NEVA_STATUS_OK) return status;
        current = next;
        if (i + 1U < count) {
            NevaRemoteObjectInfoV2 remote;
            if ((NevaStatus)(int64_t)sys_rpc(
                    current, REMOTE_OBJECT_RPC_QUERY,
                    (uint64_t)(uintptr_t)&remote, sizeof(remote))
                    != NEVA_STATUS_OK
                || remote.object_type != NEVA_OBJECT_TYPE_DIRECTORY) {
                (void)sys_handle_close(current);
                return NEVA_STATUS_NOT_FOUND;
            }
        }
    }
    if ((resolve_flags & NEVA_RESOLVE_FLAG_DIRECTORY) != 0) {
        NevaRemoteObjectInfoV2 remote;
        if ((NevaStatus)(int64_t)sys_rpc(
                current, REMOTE_OBJECT_RPC_QUERY,
                (uint64_t)(uintptr_t)&remote, sizeof(remote)) != NEVA_STATUS_OK
            || remote.object_type != NEVA_OBJECT_TYPE_DIRECTORY) {
            (void)sys_handle_close(current);
            return NEVA_STATUS_NOT_FOUND;
        }
    }
    *reply_handle = current;
    return NEVA_STATUS_OK;
}

static NevaStatus resolve_path(const NevaFsResolveV1* request,
                               uint32_t payload_length,
                               uint32_t* reply_handle) {
    VfsComponent components[VFSD_COMPONENT_MAX];
    uint32_t count = 0;
    if (split_path(request, payload_length, components, &count) < 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    VfsMount* mount = find_mount(&components[0]);
    if (!mount) return NEVA_STATUS_NOT_FOUND;
    if (mount->synthetic) {
        return count == 2
            ? resolve_synthetic(mount, &components[1],
                                request->requested_rights, reply_handle)
            : NEVA_STATUS_NOT_FOUND;
    }
    return resolve_provider_path(
        mount, components, 1, count, request->requested_rights,
        request->resolve_flags, reply_handle);
}

static NevaStatus resolve_system_ro(const NevaFsResolveV1* request,
                                    uint32_t payload_length,
                                    uint32_t* reply_handle) {
    VfsComponent components[VFSD_COMPONENT_MAX];
    uint32_t count = 0;
    if (split_path(request, payload_length, components, &count) < 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if ((request->requested_rights & ~VFSD_SYSTEM_RO_REQUEST_RIGHTS) != 0) {
        return NEVA_STATUS_ACCESS_DENIED;
    }
    return resolve_provider_path(
        &g_mounts[2], components, 0, count, request->requested_rights,
        request->resolve_flags, reply_handle);
}

static NevaStatus resolve_account_ro(const NevaFsResolveV1* request,
                                     uint32_t payload_length,
                                     uint32_t* reply_handle) {
    VfsComponent components[VFSD_COMPONENT_MAX];
    uint32_t count = 0;
    if (split_path(request, payload_length, components, &count) < 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (components[0].length != 3
        || !bytes_equal(components[0].bytes, "etc", 3)) {
        return NEVA_STATUS_NOT_FOUND;
    }
    if ((request->requested_rights & ~VFSD_ACCOUNT_RO_REQUEST_RIGHTS) != 0) {
        return NEVA_STATUS_ACCESS_DENIED;
    }
    return resolve_provider_path(
        &g_mounts[2], components, 0, count, request->requested_rights,
        request->resolve_flags, reply_handle);
}

static NevaStatus resolve_private_tmp(
        uint16_t unit, const VfsComponent components[VFSD_COMPONENT_MAX],
        uint32_t count, const NevaFsResolveV1* request,
        uint32_t* reply_handle) {
    if ((request->requested_rights
         & ~(VFSD_WRITABLE_RIGHTS | VFSD_REQUEST_META_RIGHTS)) != 0) {
        return NEVA_STATUS_ACCESS_DENIED;
    }
    if (count == 1) {
        *reply_handle = mint_object(
            NEVA_OBJECT_TYPE_DIRECTORY, NEVA_DIRECTORY_INTERFACE_ID,
            VFSD_TMP_DIRECTORY_BASE + unit + 1U,
            (1U << (DIRECTORY_RPC_QUERY - 1U))
                | (1U << (DIRECTORY_RPC_LOOKUP - 1U))
                | (1U << (DIRECTORY_RPC_CREATE - 1U))
                | (1U << (DIRECTORY_RPC_REMOVE - 1U)));
        return *reply_handle ? NEVA_STATUS_OK : NEVA_STATUS_NO_MEMORY;
    }
    if (count != 2) return NEVA_STATUS_NOT_FOUND;
    for (uint32_t slot = 0; slot < VFSD_TMP_SLOTS; slot++) {
        VfsPrivateTmp* temporary = &g_private_tmp[unit][slot];
        if (!temporary->present || components[1].length != temporary->name_length
            || !bytes_equal(components[1].bytes, temporary->name, components[1].length)) {
            continue;
        }
        uint32_t methods = private_tmp_file_methods(request->requested_rights);
        if (!methods) return NEVA_STATUS_ACCESS_DENIED;
        *reply_handle = mint_object(
            NEVA_OBJECT_TYPE_REMOTE_FILE, NEVA_FILE_INTERFACE_ID,
            VFSD_TMP_FILE_BASE + (uint64_t)unit * VFSD_TMP_SLOTS + slot + 1U,
            methods);
        return *reply_handle ? NEVA_STATUS_OK : NEVA_STATUS_NO_MEMORY;
    }
    return NEVA_STATUS_NOT_FOUND;
}

static NevaStatus resolve_unit_namespace(
        uint16_t unit, const NevaFsResolveV1* request,
        uint32_t payload_length, uint32_t* reply_handle) {
    if (unit >= g_manifest.unit_count
        || g_manifest.units[unit].kind != INIT_UNIT_SERVICE) {
        return NEVA_STATUS_STALE;
    }
    VfsComponent components[VFSD_COMPONENT_MAX];
    uint32_t count = 0;
    if (split_path(request, payload_length, components, &count) < 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (g_manifest.units[unit].private_tmp && components[0].length == 3
        && bytes_equal(components[0].bytes, "tmp", 3)) {
        return resolve_private_tmp(
            unit, components, count, request, reply_handle);
    }
    uint32_t target_count = 0;
    const InitFsRule* rule = matching_rule(
        unit, components, count, &target_count);
    if (!rule) {
        return g_manifest.units[unit].root_mode == INIT_ROOT_SYSTEM_RO
            ? resolve_system_ro(request, payload_length, reply_handle)
            : NEVA_STATUS_NOT_FOUND;
    }
    if ((request->requested_rights
         & ~(rule->rights | VFSD_REQUEST_META_RIGHTS)) != 0) {
        return NEVA_STATUS_ACCESS_DENIED;
    }
    VfsComponent provider_components[VFSD_COMPONENT_MAX];
    uint32_t source_count = 0;
    if (split_manifest_path(rule->source, provider_components,
                            &source_count) < 0
        || source_count + count - target_count > VFSD_COMPONENT_MAX) {
        return NEVA_STATUS_BAD_STATE;
    }
    for (uint32_t part = target_count; part < count; part++) {
        provider_components[source_count++] = components[part];
    }
    if (source_count == 0) return NEVA_STATUS_NOT_FOUND;
    return resolve_provider_path(
        &g_mounts[2], provider_components, 0, source_count,
        request->requested_rights, request->resolve_flags, reply_handle);
}

static NevaStatus serve_namespace(const NevaServiceInvocation* call,
                                  uint32_t* reply_handle) {
    int empty = empty_namespace_id(call->object_id);
    int system_ro = system_ro_namespace_id(call->object_id);
    int account_ro = account_ro_namespace_id(call->object_id);
    int unit_view = unit_namespace_id(call->object_id);
    if (call->object_id != VFSD_NAMESPACE_ID && !empty && !system_ro
        && !account_ro && !unit_view) {
        return NEVA_STATUS_STALE;
    }
    if (call->method == NAMESPACE_RPC_QUERY
        && call->payload_length == sizeof(NevaNamespaceInfoV1)) {
        NevaNamespaceInfoV1* info =
            (NevaNamespaceInfoV1*)(uintptr_t)call->arg0;
        uint32_t rights = 0;
        uint16_t mount_count = 0;
        uint16_t grant_count = 0;
        uint64_t root_provider_id = 0;
        uint64_t root_object_id = 0;
        if (unit_view) {
            uint16_t unit = namespace_unit(call->object_id);
            if (unit >= g_manifest.unit_count
                || g_manifest.units[unit].kind != INIT_UNIT_SERVICE) {
                return NEVA_STATUS_STALE;
            }
            if (g_manifest.units[unit].root_mode == INIT_ROOT_SYSTEM_RO) {
                rights |= VFSD_SYSTEM_RO_RIGHTS;
                mount_count++;
                root_provider_id = g_mounts[2].provider_id;
                root_object_id = g_mounts[2].root_object_id;
            }
            for (uint16_t index = 0; index < g_manifest.fs_rule_count; index++) {
                if (g_manifest.fs_rules[index].unit != unit) continue;
                rights |= g_manifest.fs_rules[index].rights
                    & VFSD_NAMESPACE_RIGHTS_MASK;
                mount_count++;
                grant_count++;
                root_provider_id = g_mounts[2].provider_id;
                root_object_id = g_mounts[2].root_object_id;
            }
            if (g_manifest.units[unit].private_tmp) {
                rights |= VFSD_WRITABLE_RIGHTS;
                mount_count++;
                grant_count++;
            }
        }
        *info = (NevaNamespaceInfoV1){
            .magic = NEVA_NAMESPACE_INFO_MAGIC,
            .version = NEVA_FILESYSTEM_ABI_VERSION,
            .size = sizeof(*info),
            .namespace_id = call->object_id,
            .generation = 1,
            .mount_generation = 1,
            .rights = unit_view ? rights
                : empty ? 0 : account_ro ? VFSD_ACCOUNT_RO_RIGHTS
                : system_ro ? VFSD_SYSTEM_RO_RIGHTS
                : HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_ENUMERATE
                    | HANDLE_RIGHT_METADATA_READ | HANDLE_RIGHT_READ_DATA
                    | HANDLE_RIGHT_WRITE_DATA | HANDLE_RIGHT_CREATE
                    | HANDLE_RIGHT_REMOVE | HANDLE_RIGHT_RENAME_LINK,
            .mount_count = unit_view ? mount_count : empty ? 0
                : (system_ro || account_ro) ? 1 : VFSD_MOUNT_MAX,
            .grant_count = unit_view ? grant_count : account_ro ? 1 : 0,
            .root_provider_id = unit_view ? root_provider_id
                : empty ? 0 : g_mounts[2].provider_id,
            .root_object_id = unit_view ? root_object_id : empty ? 0
                : account_ro ? g_account_root_object_id
                             : g_mounts[2].root_object_id,
        };
        return NEVA_STATUS_OK;
    }
    if (call->method != NAMESPACE_RPC_RESOLVE
        || call->payload_length < sizeof(NevaFsResolveV1)) {
        return NEVA_STATUS_NOT_SUPPORTED;
    }
    if (empty) {
        VfsComponent components[VFSD_COMPONENT_MAX];
        uint32_t component_count = 0;
        return split_path((NevaFsResolveV1*)(uintptr_t)call->arg0,
                          call->payload_length, components, &component_count) < 0
            ? NEVA_STATUS_INVALID_ARGUMENT : NEVA_STATUS_NOT_FOUND;
    }
    if (unit_view) {
        return resolve_unit_namespace(
            namespace_unit(call->object_id),
            (NevaFsResolveV1*)(uintptr_t)call->arg0,
            call->payload_length, reply_handle);
    }
    if (system_ro) {
        return resolve_system_ro((NevaFsResolveV1*)(uintptr_t)call->arg0,
                                 call->payload_length, reply_handle);
    }
    if (account_ro) {
        return resolve_account_ro((NevaFsResolveV1*)(uintptr_t)call->arg0,
                                  call->payload_length, reply_handle);
    }
    return resolve_path((NevaFsResolveV1*)(uintptr_t)call->arg0,
                        call->payload_length, reply_handle);
}

static int private_tmp_unit(uint64_t object_id, uint64_t base) {
    return object_id > base && object_id <= base + INITD_MAX_UNITS
        ? (int)(object_id - base - 1U) : -1;
}

static int private_tmp_file_slot(uint64_t object_id, int* slot_out) {
    if (object_id <= VFSD_TMP_FILE_BASE
        || object_id > VFSD_TMP_FILE_BASE + (uint64_t)INITD_MAX_UNITS * VFSD_TMP_SLOTS) {
        return -1;
    }
    uint64_t index = object_id - VFSD_TMP_FILE_BASE - 1U;
    if (slot_out) *slot_out = (int)(index % VFSD_TMP_SLOTS);
    return (int)(index / VFSD_TMP_SLOTS);
}

static int private_tmp_mutation(const NevaServiceInvocation* call,
                                NevaFsMutationV1** request,
                                uint8_t** name) {
    if (call->payload_length < sizeof(NevaFsMutationV1)) return 0;
    *request = (NevaFsMutationV1*)(uintptr_t)call->arg0;
    if ((*request)->magic != NEVA_MUTATION_MAGIC
        || (*request)->version != NEVA_FILESYSTEM_ABI_VERSION
        || (*request)->size != sizeof(**request)
        || (*request)->name_offset != sizeof(**request)
        || (*request)->name_length == 0
        || (*request)->name_length > NEVA_FS_COMPONENT_MAX
        || call->payload_length != sizeof(**request) + (*request)->name_length) {
        return 0;
    }
    *name = (uint8_t*)(*request) + (*request)->name_offset;
    for (uint16_t index = 0; index < (*request)->name_length; index++) {
        if ((*name)[index] < 0x20U || (*name)[index] > 0x7EU
            || (*name)[index] == '/' || (*name)[index] == '\\') return 0;
    }
    return 1;
}

static NevaStatus serve_private_tmp_directory(
        const NevaServiceInvocation* call, uint32_t* reply_handle) {
    int unit = private_tmp_unit(call->object_id, VFSD_TMP_DIRECTORY_BASE);
    if (unit < 0 || unit >= g_manifest.unit_count
        || !g_manifest.units[unit].private_tmp) {
        return NEVA_STATUS_STALE;
    }
    if (call->method == DIRECTORY_RPC_QUERY
        && call->payload_length == sizeof(NevaDirectoryInfoV1)) {
        uint32_t dir_gen = 1U;
        for (uint32_t slot = 0; slot < VFSD_TMP_SLOTS; slot++) {
            dir_gen += g_private_tmp[unit][slot].generation;
        }
        NevaDirectoryInfoV1* info =
            (NevaDirectoryInfoV1*)(uintptr_t)call->arg0;
        *info = (NevaDirectoryInfoV1){
            .magic = NEVA_DIRECTORY_INFO_MAGIC,
            .version = NEVA_FILESYSTEM_ABI_VERSION,
            .size = sizeof(*info),
            .volume_id = VFSD_TMP_DIRECTORY_BASE + unit + 1U,
            .object_id = call->object_id,
            .object_generation = 1,
            .directory_generation = dir_gen,
            .rights = VFSD_WRITABLE_RIGHTS,
        };
        return NEVA_STATUS_OK;
    }
    if (call->method == DIRECTORY_RPC_LOOKUP) {
        if (call->payload_length < sizeof(NevaFsResolveV1)) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaFsResolveV1* request = (NevaFsResolveV1*)(uintptr_t)call->arg0;
        if (request->magic != NEVA_RESOLVE_MAGIC
            || request->version != NEVA_FILESYSTEM_ABI_VERSION
            || request->size != sizeof(*request)
            || request->path_offset != sizeof(*request)
            || request->path_length == 0
            || request->path_length > NEVA_FS_COMPONENT_MAX
            || call->payload_length != sizeof(*request) + request->path_length) {
            return NEVA_STATUS_NOT_FOUND;
        }
        if ((request->requested_rights
             & ~(VFSD_WRITABLE_RIGHTS | VFSD_REQUEST_META_RIGHTS)) != 0) {
            return NEVA_STATUS_ACCESS_DENIED;
        }
        uint32_t methods = private_tmp_file_methods(request->requested_rights);
        if (!methods) return NEVA_STATUS_ACCESS_DENIED;
        for (uint32_t slot = 0; slot < VFSD_TMP_SLOTS; slot++) {
            VfsPrivateTmp* temporary = &g_private_tmp[unit][slot];
            if (!temporary->present
                || request->path_length != temporary->name_length
                || !bytes_equal((uint8_t*)request + request->path_offset,
                                temporary->name, request->path_length)) {
                continue;
            }
            *reply_handle = mint_object(
                NEVA_OBJECT_TYPE_REMOTE_FILE, NEVA_FILE_INTERFACE_ID,
                VFSD_TMP_FILE_BASE + (uint64_t)unit * VFSD_TMP_SLOTS + slot + 1U,
                methods);
            return *reply_handle ? NEVA_STATUS_OK : NEVA_STATUS_NO_MEMORY;
        }
        return NEVA_STATUS_NOT_FOUND;
    }
    NevaFsMutationV1* request;
    uint8_t* name;
    if ((call->method != DIRECTORY_RPC_CREATE
         && call->method != DIRECTORY_RPC_REMOVE)
        || !private_tmp_mutation(call, &request, &name)) {
        return NEVA_STATUS_NOT_SUPPORTED;
    }
    if (call->method == DIRECTORY_RPC_CREATE) {
        if (request->kind != NEVA_FS_KIND_FILE) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        int free_slot = -1;
        for (uint32_t slot = 0; slot < VFSD_TMP_SLOTS; slot++) {
            VfsPrivateTmp* candidate = &g_private_tmp[unit][slot];
            if (candidate->present) {
                if (request->name_length == candidate->name_length
                    && bytes_equal(name, candidate->name, request->name_length)) {
                    return NEVA_STATUS_ALREADY_EXISTS;
                }
            } else if (free_slot < 0) {
                free_slot = (int)slot;
            }
        }
        if (free_slot < 0) return NEVA_STATUS_LIMIT_REACHED;
        VfsPrivateTmp* temporary = &g_private_tmp[unit][free_slot];
        temporary->present = 1;
        temporary->name_length = (uint8_t)request->name_length;
        temporary->data_length = 0;
        temporary->mode = 0600;
        temporary->generation++;
        memcpy(temporary->name, name, request->name_length);
        *reply_handle = mint_object(
            NEVA_OBJECT_TYPE_REMOTE_FILE, NEVA_FILE_INTERFACE_ID,
            VFSD_TMP_FILE_BASE + (uint64_t)unit * VFSD_TMP_SLOTS
                + (uint64_t)free_slot + 1U,
            private_tmp_file_methods(request->requested_rights));
        return *reply_handle ? NEVA_STATUS_OK : NEVA_STATUS_NO_MEMORY;
    }
    for (uint32_t slot = 0; slot < VFSD_TMP_SLOTS; slot++) {
        VfsPrivateTmp* temporary = &g_private_tmp[unit][slot];
        if (!temporary->present || request->name_length != temporary->name_length
            || !bytes_equal(name, temporary->name, request->name_length)) {
            continue;
        }
        uint32_t next_gen = temporary->generation + 1U;
        memset(temporary, 0, sizeof(*temporary));
        temporary->generation = next_gen;
        return NEVA_STATUS_OK;
    }
    return NEVA_STATUS_NOT_FOUND;
}

static NevaStatus serve_private_tmp_file(const NevaServiceInvocation* call) {
    int slot = 0;
    int unit = private_tmp_file_slot(call->object_id, &slot);
    if (unit < 0 || unit >= g_manifest.unit_count
        || !g_manifest.units[unit].private_tmp
        || !g_private_tmp[unit][slot].present) return NEVA_STATUS_STALE;
    VfsPrivateTmp* temporary = &g_private_tmp[unit][slot];
    if (call->method == REMOTE_FILE_RPC_QUERY
        && call->payload_length == sizeof(NevaRemoteFileInfoV1)) {
        NevaRemoteFileInfoV1* info =
            (NevaRemoteFileInfoV1*)(uintptr_t)call->arg0;
        *info = (NevaRemoteFileInfoV1){
            .magic = NEVA_FILE_INFO_MAGIC,
            .version = NEVA_FILESYSTEM_ABI_VERSION,
            .size = sizeof(*info),
            .volume_id = VFSD_TMP_DIRECTORY_BASE + unit + 1U,
            .object_id = call->object_id,
            .object_generation = temporary->generation,
            .rights = HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_WRITE_DATA
                | HANDLE_RIGHT_METADATA_READ | HANDLE_RIGHT_METADATA_WRITE,
            .byte_size = temporary->data_length,
            .change_generation = temporary->generation,
            .mode = temporary->mode ? temporary->mode : 0600,
        };
        return NEVA_STATUS_OK;
    }
    if (call->method == REMOTE_FILE_RPC_SET_METADATA
        && call->payload_length == sizeof(NevaFileMetadataV1)) {
        NevaFileMetadataV1* meta =
            (NevaFileMetadataV1*)(uintptr_t)call->arg0;
        if (meta->magic != NEVA_FILE_METADATA_MAGIC
            || meta->version != NEVA_FILESYSTEM_ABI_VERSION
            || meta->size != sizeof(*meta)
            || meta->reserved != 0) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        if (meta->expected_change_generation != temporary->generation) {
            return NEVA_STATUS_STALE;
        }
        temporary->mode = (uint16_t)(meta->mode & 0777U);
        temporary->generation++;
        return NEVA_STATUS_OK;
    }
    if (call->method == REMOTE_FILE_RPC_RESIZE
        && call->payload_length == sizeof(NevaFileResizeV1)) {
        NevaFileResizeV1* resize = (NevaFileResizeV1*)(uintptr_t)call->arg0;
        if (resize->magic != NEVA_FILE_RESIZE_MAGIC
            || resize->version != NEVA_FILESYSTEM_ABI_VERSION
            || resize->size != sizeof(*resize)
            || resize->byte_size > VFSD_TMP_DATA_MAX) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        if (resize->byte_size > temporary->data_length) {
            memset(temporary->data + temporary->data_length, 0,
                   resize->byte_size - temporary->data_length);
        }
        temporary->data_length = (uint16_t)resize->byte_size;
        temporary->generation++;
        return NEVA_STATUS_OK;
    }
    if (call->method == REMOTE_FILE_RPC_SYNC && call->payload_length == 0) {
        return NEVA_STATUS_OK;
    }
    if ((call->method != REMOTE_FILE_RPC_READ_AT
         && call->method != REMOTE_FILE_RPC_WRITE_AT)
        || call->payload_length != sizeof(NevaFileIoV1) || !call->handle) {
        return NEVA_STATUS_NOT_SUPPORTED;
    }
    NevaFileIoV1* io = (NevaFileIoV1*)(uintptr_t)call->arg0;
    uint64_t ceiling = call->method == REMOTE_FILE_RPC_WRITE_AT
        ? VFSD_TMP_DATA_MAX : temporary->data_length;
    if (io->magic != NEVA_FILE_IO_MAGIC
        || io->version != NEVA_FILESYSTEM_ABI_VERSION
        || io->size != sizeof(*io) || io->flags != 0 || io->reserved != 0
        || io->offset > ceiling || io->data_length > ceiling - io->offset
        || io->data_offset > 4096U
        || io->data_length > 4096U - io->data_offset) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint8_t* mapping = (uint8_t*)sys_shm_map(call->handle);
    if (!mapping || mapping == (void*)-1) return NEVA_STATUS_BAD_HANDLE;
    if (call->method == REMOTE_FILE_RPC_WRITE_AT) {
        memcpy(temporary->data + io->offset, mapping + io->data_offset,
               io->data_length);
        if (io->offset + io->data_length > temporary->data_length) {
            temporary->data_length = (uint16_t)(io->offset + io->data_length);
        }
        temporary->generation++;
    } else {
        memcpy(mapping + io->data_offset, temporary->data + io->offset,
               io->data_length);
    }
    return sys_shm_unmap(call->handle) < 0
        ? NEVA_STATUS_BAD_STATE : NEVA_STATUS_OK;
}

static uint32_t append_uint(char* bytes, uint32_t value) {
    char reverse[10];
    uint32_t count = 0;
    do {
        reverse[count++] = (char)('0' + value % 10U);
        value /= 10U;
    } while (value != 0);
    for (uint32_t i = 0; i < count; i++) bytes[i] = reverse[count - i - 1U];
    return count;
}

static NevaStatus serve_synthetic_file(const NevaServiceInvocation* call) {
    int is_null = call->object_id == VFSD_SYNTH_DEV_NULL;
    int is_self = call->object_id == VFSD_SYNTH_PROC_SELF;
    if (!is_null && !is_self) return NEVA_STATUS_STALE;
    char content[32] = "pid=";
    uint32_t content_length = 0;
    if (is_self) {
        content_length = 4U + append_uint(content + 4, call->caller_pid);
        content[content_length++] = '\n';
    }
    if (call->method == REMOTE_FILE_RPC_QUERY
        && call->payload_length == sizeof(NevaRemoteFileInfoV1)) {
        NevaRemoteFileInfoV1* info =
            (NevaRemoteFileInfoV1*)(uintptr_t)call->arg0;
        *info = (NevaRemoteFileInfoV1){
            .magic = NEVA_FILE_INFO_MAGIC,
            .version = NEVA_FILESYSTEM_ABI_VERSION,
            .size = sizeof(*info),
            .volume_id = is_null ? 0xD000U : 0xE000U,
            .object_id = call->object_id,
            .object_generation = 1,
            .rights = HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_METADATA_READ
                | (is_null ? HANDLE_RIGHT_WRITE_DATA : 0),
            .byte_size = is_null ? 0 : content_length,
            .change_generation = 1,
            .mode = is_null ? 0666 : 0444,
        };
        return NEVA_STATUS_OK;
    }
    if (call->method == REMOTE_FILE_RPC_SYNC && call->payload_length == 0) {
        return NEVA_STATUS_OK;
    }
    if ((call->method == REMOTE_FILE_RPC_READ_AT
         || call->method == REMOTE_FILE_RPC_WRITE_AT)
        && call->payload_length == sizeof(NevaFileIoV1) && call->handle) {
        NevaFileIoV1* io = (NevaFileIoV1*)(uintptr_t)call->arg0;
        if (io->magic != NEVA_FILE_IO_MAGIC
            || io->version != NEVA_FILESYSTEM_ABI_VERSION
            || io->size != sizeof(*io) || io->data_offset > 4096U
            || io->data_length > 4096U - io->data_offset) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        if (call->method == REMOTE_FILE_RPC_WRITE_AT) {
            return is_null ? NEVA_STATUS_OK : NEVA_STATUS_ACCESS_DENIED;
        }
        if (is_null || io->offset > content_length
            || io->data_length > content_length - io->offset) {
            return is_null ? NEVA_STATUS_OK : NEVA_STATUS_INVALID_ARGUMENT;
        }
        uint8_t* mapping = (uint8_t*)sys_shm_map(call->handle);
        if (!mapping || mapping == (void*)-1) return NEVA_STATUS_BAD_HANDLE;
        memcpy(mapping + io->data_offset, content + io->offset, io->data_length);
        return sys_shm_unmap(call->handle) < 0
            ? NEVA_STATUS_BAD_STATE : NEVA_STATUS_OK;
    }
    return NEVA_STATUS_NOT_SUPPORTED;
}

void main(void) {
    if (read_manifest() < 0) sys_exit(1);
    g_mounts[0] = (VfsMount){
        .name = "fat32", .name_length = 5,
        .provider = startup_handle("fat32", NEVA_OBJECT_TYPE_MOUNT_PROVIDER),
    };
    g_mounts[1] = (VfsMount){
        .name = "ext4", .name_length = 4,
        .provider = startup_handle("ext4", NEVA_OBJECT_TYPE_MOUNT_PROVIDER),
    };
    g_mounts[2] = (VfsMount){
        .name = "nevfs", .name_length = 5,
        .provider = startup_handle("nevfs", NEVA_OBJECT_TYPE_MOUNT_PROVIDER),
    };
    g_mounts[3] = (VfsMount){
        .name = "dev", .name_length = 3, .synthetic = 1,
    };
    g_mounts[4] = (VfsMount){
        .name = "proc", .name_length = 4, .synthetic = 2,
    };
    for (uint32_t i = 0; i < 3; i++) {
        if (NEVA_SILT_MINIMAL && i < 2 && !g_mounts[i].provider) continue;
        if (!g_mounts[i].provider || provider_probe(&g_mounts[i]) < 0) {
            sys_exit(1);
        }
    }
    if (probe_account_root() < 0) sys_exit(1);
    g_activation = startup_handle("activation", NEVA_OBJECT_TYPE_SERVICE_PORT);
    neva_println(NEVA_SILT_MINIMAL ? "SILT_VFS: NevFS provider ready"
                              : "B5_EL0_PROVIDERS: fat32/ext4/nevfs PASS");
    uint32_t binding = neva_activation_bind();
    if (!g_activation || !binding || !notify_ready()) sys_exit(1);
    while (1) {
        NevaServiceInvocation call = sys_service_recv(
            binding, NEVA_DEADLINE_INFINITE);
        if (call.status == NEVA_STATUS_WOULD_BLOCK) continue;
        if (call.status != NEVA_STATUS_OK) sys_exit(1);
        uint32_t reply_handle = 0;
        NevaStatus status = call.interface_id == NEVA_NAMESPACE_INTERFACE_ID
            ? serve_namespace(&call, &reply_handle)
            : call.interface_id == NEVA_DIRECTORY_INTERFACE_ID
                ? serve_private_tmp_directory(&call, &reply_handle)
                : call.interface_id == NEVA_FILE_INTERFACE_ID
                    ? (private_tmp_file_slot(call.object_id, NULL) >= 0
                           ? serve_private_tmp_file(&call)
                           : serve_synthetic_file(&call))
                    : NEVA_STATUS_BAD_HANDLE;
        if (sys_service_reply(binding, call.invocation,
                              (uint64_t)(int64_t)status, reply_handle)
            != NEVA_STATUS_OK && reply_handle) {
            (void)sys_handle_close(reply_handle);
        }
    }
}
