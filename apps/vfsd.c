#include "libneva.h"

#include "filesystem_service.h"

#define INITD_CONTROL_READY 1U
#define VFSD_NAMESPACE_ID 1ULL
#define VFSD_MOUNT_MAX 5U
#define VFSD_COMPONENT_MAX 16U
#define VFSD_SYNTH_DEV_NULL 0xD001ULL
#define VFSD_SYNTH_PROC_SELF 0xE001ULL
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

static VfsMount g_mounts[VFSD_MOUNT_MAX];
static uint32_t g_activation;
static uint64_t g_account_root_object_id;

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

static NevaStatus serve_namespace(const NevaServiceInvocation* call,
                                  uint32_t* reply_handle) {
    int empty = empty_namespace_id(call->object_id);
    int system_ro = system_ro_namespace_id(call->object_id);
    int account_ro = account_ro_namespace_id(call->object_id);
    if (call->object_id != VFSD_NAMESPACE_ID && !empty && !system_ro
        && !account_ro) {
        return NEVA_STATUS_STALE;
    }
    if (call->method == NAMESPACE_RPC_QUERY
        && call->payload_length == sizeof(NevaNamespaceInfoV1)) {
        NevaNamespaceInfoV1* info =
            (NevaNamespaceInfoV1*)(uintptr_t)call->arg0;
        *info = (NevaNamespaceInfoV1){
            .magic = NEVA_NAMESPACE_INFO_MAGIC,
            .version = NEVA_FILESYSTEM_ABI_VERSION,
            .size = sizeof(*info),
            .namespace_id = call->object_id,
            .generation = 1,
            .mount_generation = 1,
            .rights = empty ? 0 : account_ro ? VFSD_ACCOUNT_RO_RIGHTS
                : system_ro ? VFSD_SYSTEM_RO_RIGHTS
                : HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_ENUMERATE
                    | HANDLE_RIGHT_METADATA_READ | HANDLE_RIGHT_READ_DATA
                    | HANDLE_RIGHT_WRITE_DATA | HANDLE_RIGHT_CREATE
                    | HANDLE_RIGHT_REMOVE | HANDLE_RIGHT_RENAME_LINK,
            .mount_count = empty ? 0
                : (system_ro || account_ro) ? 1 : VFSD_MOUNT_MAX,
            .grant_count = account_ro ? 1 : 0,
            .root_provider_id = empty ? 0 : g_mounts[2].provider_id,
            .root_object_id = empty ? 0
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
        if (!g_mounts[i].provider || provider_probe(&g_mounts[i]) < 0) {
            sys_exit(1);
        }
    }
    if (probe_account_root() < 0) sys_exit(1);
    g_activation = startup_handle("activation", NEVA_OBJECT_TYPE_SERVICE_PORT);
    neva_println("B5_EL0_PROVIDERS: fat32/ext4/nevfs PASS");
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
            : call.interface_id == NEVA_FILE_INTERFACE_ID
                ? serve_synthetic_file(&call) : NEVA_STATUS_BAD_HANDLE;
        if (sys_service_reply(binding, call.invocation,
                              (uint64_t)(int64_t)status, reply_handle)
            != NEVA_STATUS_OK && reply_handle) {
            (void)sys_handle_close(reply_handle);
        }
    }
}
