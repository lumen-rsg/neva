// One-shot account-store verifier. Its only filesystem authority is the
// manifest-derived writable /etc view supplied by initd.

#include "libneva.h"
#include "filesystem_service.h"

#define INITD_CONTROL_READY 1U

static uint32_t startup_handle(const char* name, uint32_t type) {
    NevaStartupHandleV1 record;
    if (neva_startup_find(name, &record) != NEVA_STATUS_OK
        || (type != 0 && record.object_type != type)) {
        return NEVA_INVALID_HANDLE;
    }
    return record.handle;
}

static int account_file_present(uint32_t root, const char* path) {
    uint16_t length = (uint16_t)strlen(path);
    uint8_t payload[sizeof(NevaFsResolveV1) + NEVA_FS_PATH_MAX] = { 0 };
    NevaFsResolveV1* request = (NevaFsResolveV1*)payload;
    *request = (NevaFsResolveV1){
        .magic = NEVA_RESOLVE_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(*request),
        .path_offset = sizeof(*request),
        .path_length = length,
        .requested_rights = HANDLE_RIGHT_METADATA_READ,
        .expected_namespace_generation = 1,
    };
    memcpy(payload + sizeof(*request), path, length);
    NevaServiceResult opened = sys_service_call(
        root, NAMESPACE_RPC_RESOLVE, (uint64_t)(uintptr_t)payload,
        0, 0, sizeof(*request) + length, NEVA_DEADLINE_INFINITE);
    NevaRemoteFileInfoV1 info;
    int valid = opened.status == NEVA_STATUS_OK && opened.handle
        && sys_service_call(
               opened.handle, REMOTE_FILE_RPC_QUERY,
               (uint64_t)(uintptr_t)&info, 0, 0, sizeof(info),
               NEVA_DEADLINE_INFINITE).status == NEVA_STATUS_OK
        && info.byte_size != 0;
    if (opened.handle) (void)sys_handle_close(opened.handle);
    return valid;
}

static void notify_ready(void) {
    uint32_t control = startup_handle("control", NEVA_OBJECT_TYPE_REMOTE_OBJECT);
    const NevaStartupInfoV1* startup =
        (const NevaStartupInfoV1*)(uintptr_t)USER_STARTUP_INFO_BASE;
    NevaServiceResult result = sys_service_call(
        control, INITD_CONTROL_READY, startup->unit_id,
        startup->instance_generation, 0, 0, NEVA_DEADLINE_INFINITE);
    if (!control || result.status != NEVA_STATUS_OK) {
        neva_print("provisiond: readiness status=");
        neva_print_int((uint64_t)(int64_t)result.status);
        neva_putc('\n');
        neva_println("provisiond: readiness failed");
        sys_exit(1);
    }
}

void main(void) {
    uint32_t root = startup_handle("fs.root", NEVA_OBJECT_TYPE_NAMESPACE_VIEW);
    NevaStartupHandleV1 forbidden;
    if (!root || neva_startup_find("vfs", &forbidden) != NEVA_STATUS_NOT_FOUND
        || !account_file_present(root, "/etc/passwd")
        || !account_file_present(root, "/etc/shadow")
        || !account_file_present(root, "/etc/group")) sys_exit(1);
    neva_println("B6_PROVISION_VIEW: remote account grant/no bootstrap VFS PASS");
    neva_println("provisiond: complete");
    notify_ready();
    sys_exit(0);
}
