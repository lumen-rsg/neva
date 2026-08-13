#include "libneva.h"

#include "filesystem_service.h"

static int expected_content(uint32_t index, const uint8_t* bytes) {
    static const char* values[] = {
        "Hello from FAT32!\n", "Hello from ext4!\n", "Hello from Neva!",
    };
    size_t length = strlen(values[index]);
    return memcmp(bytes, values[index], length) == 0;
}

static int read_path(uint32_t namespace_handle, const char* path,
                     uint32_t index) {
    size_t path_length = strlen(path);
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
        sizeof(*resolve) + path_length, NEVA_DEADLINE_INFINITE);
    if (opened.status != NEVA_STATUS_OK || !opened.handle) {
        neva_print("B5_VFSD: resolve FAIL path=");
        neva_println(path);
        return -1;
    }
    NevaRemoteFileInfoV1 info;
    uint32_t shm = sys_shm_create(4096);
    uint8_t* mapping = (uint8_t*)sys_shm_map(shm);
    uint32_t transfer = sys_handle_dup(
        shm, HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_TRANSFER);
    NevaFileIoV1 io = {
        .magic = NEVA_FILE_IO_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(io),
        .data_region_handle = transfer,
        .data_length = 64,
        .expected_change_generation = 1,
    };
    NevaStatus query = sys_service_call(
        opened.handle, REMOTE_FILE_RPC_QUERY,
        (uint64_t)(uintptr_t)&info, 0, 0, sizeof(info),
        NEVA_DEADLINE_INFINITE).status;
    if (query == NEVA_STATUS_OK && info.byte_size < io.data_length) {
        io.data_length = (uint32_t)info.byte_size;
    }
    NevaServiceResult read = sys_service_call(
        opened.handle, REMOTE_FILE_RPC_READ_AT,
        (uint64_t)(uintptr_t)&io, 0, transfer, sizeof(io),
        NEVA_DEADLINE_INFINITE);
    int result = query == NEVA_STATUS_OK && read.status == NEVA_STATUS_OK
        && expected_content(index, mapping) ? 0 : -1;
    if (result < 0) {
        neva_print("B5_VFSD: read FAIL path=");
        neva_print(path);
        neva_print(" query=");
        neva_print_int((uint64_t)(int64_t)query);
        neva_print(" read=");
        neva_print_int((uint64_t)(int64_t)read.status);
        neva_print(" first=");
        neva_print_int(mapping ? mapping[0] : UINT64_MAX);
        neva_putc('\n');
    }
    (void)sys_handle_close(opened.handle);
    (void)sys_shm_unmap(shm);
    return result;
}

void main(void) {
    NevaStartupHandleV1 record;
    uint32_t namespace_handle = neva_startup_find("namespace", &record)
            == NEVA_STATUS_OK
        ? record.handle : 0;
    NevaNamespaceInfoV1 info;
    if (!namespace_handle
        || record.object_type != NEVA_OBJECT_TYPE_NAMESPACE_VIEW
        || sys_service_call(
               namespace_handle, NAMESPACE_RPC_QUERY,
               (uint64_t)(uintptr_t)&info, 0, 0, sizeof(info),
               NEVA_DEADLINE_INFINITE).status != NEVA_STATUS_OK
        || info.mount_count != 3
        || read_path(namespace_handle, "fat32/test.txt", 0) < 0
        || read_path(namespace_handle, "ext4/test.txt", 1) < 0
        || read_path(namespace_handle, "nevfs/test.txt", 2) < 0) {
        neva_println("B5_VFSD: FAIL");
        sys_exit(1);
    }
    neva_println("B5_VFSD: namespace/data PASS");
    sys_exit(0);
}
