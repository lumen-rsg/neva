#include "libneva.h"

#include "filesystem_service.h"

#define INITD_CONTROL_READY 1U
#define VFSD_NAMESPACE_ID 1ULL

typedef struct {
    const char* name;
    uint16_t name_length;
    uint32_t provider;
    uint64_t provider_id;
} VfsMount;

static VfsMount g_mounts[3];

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

static int provider_open_file(const VfsMount* mount, uint32_t* file) {
    NevaServiceResult root = sys_service_call(
        mount->provider, MOUNT_PROVIDER_RPC_OPEN_ROOT,
        0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
    uint8_t payload[sizeof(NevaFsResolveV1) + 8] = { 0 };
    NevaFsResolveV1* lookup = (NevaFsResolveV1*)payload;
    *lookup = (NevaFsResolveV1){
        .magic = NEVA_RESOLVE_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(*lookup),
        .path_offset = sizeof(*lookup),
        .path_length = 8,
        .requested_rights = HANDLE_RIGHT_READ_DATA
            | HANDLE_RIGHT_METADATA_READ | HANDLE_RIGHT_RPC
            | HANDLE_RIGHT_TRANSFER,
    };
    memcpy(payload + sizeof(*lookup), "test.txt", 8);
    NevaServiceResult result = root.status == NEVA_STATUS_OK
        ? sys_service_call(
              root.handle, DIRECTORY_RPC_LOOKUP,
              (uint64_t)(uintptr_t)payload, 0, 0, sizeof(payload),
              NEVA_DEADLINE_INFINITE)
        : (NevaServiceResult){ .status = root.status };
    if (root.handle) (void)sys_handle_close(root.handle);
    if (result.status != NEVA_STATUS_OK || !result.handle) return -1;
    *file = result.handle;
    return 0;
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
    uint32_t file = 0;
    int result = provider_open_file(mount, &file);
    if (file) (void)sys_handle_close(file);
    return result;
}

static const VfsMount* resolve_mount(const uint8_t* path, uint16_t length,
                                     const uint8_t** relative,
                                     uint16_t* relative_length) {
    for (uint32_t i = 0; i < 3; i++) {
        if (length == g_mounts[i].name_length + 9U
            && bytes_equal(path, g_mounts[i].name, g_mounts[i].name_length)
            && path[g_mounts[i].name_length] == '/') {
            *relative = path + g_mounts[i].name_length + 1U;
            *relative_length = 8;
            return &g_mounts[i];
        }
    }
    return NULL;
}

static NevaStatus serve_namespace(const NevaServiceInvocation* call,
                                  uint32_t* reply_handle) {
    if (call->object_id != VFSD_NAMESPACE_ID) return NEVA_STATUS_STALE;
    if (call->method == NAMESPACE_RPC_QUERY
        && call->payload_length == sizeof(NevaNamespaceInfoV1)) {
        NevaNamespaceInfoV1* info =
            (NevaNamespaceInfoV1*)(uintptr_t)call->arg0;
        *info = (NevaNamespaceInfoV1){
            .magic = NEVA_NAMESPACE_INFO_MAGIC,
            .version = NEVA_FILESYSTEM_ABI_VERSION,
            .size = sizeof(*info),
            .namespace_id = VFSD_NAMESPACE_ID,
            .generation = 1,
            .mount_generation = 1,
            .rights = HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_METADATA_READ
                | HANDLE_RIGHT_READ_DATA,
            .mount_count = 3,
            .root_provider_id = g_mounts[2].provider_id,
            .root_object_id = g_mounts[2].provider_id + 0x100U,
        };
        return NEVA_STATUS_OK;
    }
    if (call->method != NAMESPACE_RPC_RESOLVE
        || call->payload_length < sizeof(NevaFsResolveV1)) {
        return NEVA_STATUS_NOT_SUPPORTED;
    }
    NevaFsResolveV1* request = (NevaFsResolveV1*)(uintptr_t)call->arg0;
    if (request->magic != NEVA_RESOLVE_MAGIC
        || request->version != NEVA_FILESYSTEM_ABI_VERSION
        || request->size != sizeof(*request)
        || request->path_offset != sizeof(*request)
        || request->path_length != call->payload_length - sizeof(*request)
        || request->expected_namespace_generation != 1
        || (request->resolve_flags & ~NEVA_RESOLVE_FLAGS_MASK) != 0
        || (request->open_flags & ~NEVA_OPEN_FLAGS_MASK) != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    const uint8_t* relative = NULL;
    uint16_t relative_length = 0;
    const VfsMount* mount = resolve_mount(
        (uint8_t*)request + request->path_offset, request->path_length,
        &relative, &relative_length);
    if (!mount || relative_length != 8
        || !bytes_equal(relative, "test.txt", 8)) {
        return NEVA_STATUS_NOT_FOUND;
    }
    return provider_open_file(mount, reply_handle) == 0
        ? NEVA_STATUS_OK : NEVA_STATUS_NOT_FOUND;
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
    for (uint32_t i = 0; i < 3; i++) {
        if (!g_mounts[i].provider || provider_probe(&g_mounts[i]) < 0) {
            sys_exit(1);
        }
    }
    neva_println("B5_EL0_PROVIDERS: fat32/ext4/nevfs PASS");
    uint32_t binding = neva_activation_bind();
    if (!binding || !notify_ready()) sys_exit(1);
    while (1) {
        NevaServiceInvocation call = sys_service_recv(
            binding, NEVA_DEADLINE_INFINITE);
        if (call.status == NEVA_STATUS_WOULD_BLOCK) continue;
        if (call.status != NEVA_STATUS_OK) sys_exit(1);
        uint32_t reply_handle = 0;
        NevaStatus status = call.interface_id == NEVA_NAMESPACE_INTERFACE_ID
            ? serve_namespace(&call, &reply_handle) : NEVA_STATUS_BAD_HANDLE;
        if (sys_service_reply(binding, call.invocation,
                              (uint64_t)(int64_t)status, reply_handle)
            != NEVA_STATUS_OK && reply_handle) {
            (void)sys_handle_close(reply_handle);
        }
    }
}
