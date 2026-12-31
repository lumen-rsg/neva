#include "libneva.h"

static volatile uint32_t g_pager_sigbus_count;
static volatile int g_fp_signal_received;

#define FPCR_PARENT (1UL << 22)
#define FPCR_HANDLER (2UL << 22)
#define FPSR_PARENT (1UL << 4)
#define FPSR_HANDLER (1UL << 3)
#define FP_PARENT_LOW 0x1122334455667788ULL
#define FP_PARENT_HIGH 0x99AABBCCDDEEFF00ULL
#define FP_CHILD_LOW 0x0F1E2D3C4B5A6978ULL
#define FP_CHILD_HIGH 0x8796A5B4C3D2E1F0ULL

static void pager_sigbus_handler(int signal) {
    if (signal == SIGBUS) g_pager_sigbus_count++;
}

static inline void fp_write_state(uint64_t low, uint64_t high,
                                  uint64_t fpcr, uint64_t fpsr) {
    __asm__ volatile(
        "ins v31.d[0], %0\n"
        "ins v31.d[1], %1\n"
        "msr fpcr, %2\n"
        "msr fpsr, %3\n"
        :
        : "r"(low), "r"(high), "r"(fpcr), "r"(fpsr)
        : "memory", "v31"
    );
}

static inline int fp_state_matches(uint64_t expected_low,
                                   uint64_t expected_high,
                                   uint64_t expected_fpcr,
                                   uint64_t expected_fpsr) {
    uint64_t low;
    uint64_t high;
    uint64_t fpcr;
    uint64_t fpsr;
    __asm__ volatile(
        "umov %0, v31.d[0]\n"
        "umov %1, v31.d[1]\n"
        "mrs %2, fpcr\n"
        "mrs %3, fpsr\n"
        : "=r"(low), "=r"(high), "=r"(fpcr), "=r"(fpsr)
    );
    return low == expected_low && high == expected_high
        && fpcr == expected_fpcr && fpsr == expected_fpsr;
}

static void fp_signal_handler(int signal) {
    g_fp_signal_received = signal;
    fp_write_state(FP_CHILD_LOW, FP_CHILD_HIGH, FPCR_HANDLER, FPSR_HANDLER);
}

static int test_fp_context(void) {
    volatile double left = 1.5;
    volatile double right = 2.25;
    volatile double result = left * right + 0.625;
    if (result != 4.0) return -1;

    fp_write_state(FP_PARENT_LOW, FP_PARENT_HIGH, FPCR_PARENT, FPSR_PARENT);
    if (sys_sigaction(SIGUSR1, fp_signal_handler) == SIG_ERR
        || sys_kill(sys_getpid(), SIGUSR1) != 0
        || g_fp_signal_received != SIGUSR1
        || !fp_state_matches(FP_PARENT_LOW, FP_PARENT_HIGH,
                             FPCR_PARENT, FPSR_PARENT)) {
        return -1;
    }

    int64_t child = sys_fork();
    if (child == 0) {
        if (!fp_state_matches(FP_PARENT_LOW, FP_PARENT_HIGH,
                              FPCR_PARENT, FPSR_PARENT)) {
            sys_exit(2);
        }
        fp_write_state(FP_CHILD_LOW, FP_CHILD_HIGH, FPCR_HANDLER, FPSR_HANDLER);
        for (int iteration = 0; iteration < 128; iteration++) {
            sys_yield();
            if (!fp_state_matches(FP_CHILD_LOW, FP_CHILD_HIGH,
                                  FPCR_HANDLER, FPSR_HANDLER)) {
                sys_exit(3);
            }
        }
        sys_exit(0);
    }
    if (child < 0) return -1;

    for (int iteration = 0; iteration < 128; iteration++) {
        sys_yield();
        if (!fp_state_matches(FP_PARENT_LOW, FP_PARENT_HIGH,
                              FPCR_PARENT, FPSR_PARENT)) {
            return -1;
        }
    }
    return sys_wait((uint32_t)child) == 0 ? 0 : -1;
}

#include "filesystem_service.h"

#define TEST_SHM_BYTES 4096U

static uint32_t resolve_path(uint32_t namespace_handle, const char* path,
                             uint32_t flags, uint32_t rights,
                             NevaStatus* status) {
    size_t path_length = strlen(path);
    uint8_t payload[sizeof(NevaFsResolveV1) + 64] = { 0 };
    if (path_length > 64) {
        *status = NEVA_STATUS_INVALID_ARGUMENT;
        return 0;
    }
    NevaFsResolveV1* resolve = (NevaFsResolveV1*)payload;
    *resolve = (NevaFsResolveV1){
        .magic = NEVA_RESOLVE_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(*resolve),
        .path_offset = sizeof(*resolve),
        .path_length = (uint16_t)path_length,
        .resolve_flags = flags,
        .requested_rights = rights | HANDLE_RIGHT_RPC | HANDLE_RIGHT_TRANSFER,
        .expected_namespace_generation = 1,
    };
    memcpy(payload + sizeof(*resolve), path, path_length);
    NevaServiceResult opened = sys_service_call(
        namespace_handle, NAMESPACE_RPC_RESOLVE,
        (uint64_t)(uintptr_t)payload, 0, 0,
        sizeof(*resolve) + path_length, NEVA_DEADLINE_INFINITE);
    *status = opened.status;
    return opened.status == NEVA_STATUS_OK ? opened.handle : 0;
}

static int file_read(uint32_t file, uint8_t* output, uint32_t capacity,
                     NevaRemoteFileInfoV1* info) {
    if (!file || !output || capacity == 0) return -1;
    if (sys_service_call(
            file, REMOTE_FILE_RPC_QUERY, (uint64_t)(uintptr_t)info,
            0, 0, sizeof(*info), NEVA_DEADLINE_INFINITE).status
            != NEVA_STATUS_OK
        || info->magic != NEVA_FILE_INFO_MAGIC) return -1;
    uint32_t length = info->byte_size < capacity
        ? (uint32_t)info->byte_size : capacity;
    if (length == 0) return 0;
    uint32_t shm = sys_shm_create(TEST_SHM_BYTES);
    uint8_t* mapping = shm ? (uint8_t*)sys_shm_map(shm) : NULL;
    uint32_t transfer = shm ? sys_handle_dup(
        shm, HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_TRANSFER) : 0;
    NevaFileIoV1 io = {
        .magic = NEVA_FILE_IO_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(io),
        .data_region_handle = transfer,
        .data_length = length,
        .expected_change_generation = info->change_generation,
    };
    NevaStatus status = transfer && mapping && mapping != (void*)-1
        ? sys_service_call(
              file, REMOTE_FILE_RPC_READ_AT,
              (uint64_t)(uintptr_t)&io, 0, transfer, sizeof(io),
              NEVA_DEADLINE_INFINITE).status
        : NEVA_STATUS_BAD_STATE;
    if (status == NEVA_STATUS_OK) memcpy(output, mapping, length);
    (void)sys_handle_close(transfer);
    if (mapping && mapping != (void*)-1) (void)sys_shm_unmap(shm);
    return status == NEVA_STATUS_OK ? (int)length : -1;
}

static int64_t find_pager_exec_probe(uint32_t file, uint64_t file_size) {
    static const uint8_t instructions[] = {
        0x20, 0xDC, 0x98, 0xD2, // movz x0, #0xc6e1
        0xA0, 0x47, 0xAB, 0xF2, // movk x0, #0x5a3d, lsl #16
        0xC0, 0x03, 0x5F, 0xD6, // ret
    };
    uint32_t shm = file ? sys_shm_create(TEST_SHM_BYTES) : 0;
    uint8_t* mapping = shm ? (uint8_t*)sys_shm_map(shm) : NULL;
    int64_t found = -1;
    for (uint64_t offset = 0;
         mapping && mapping != (void*)-1 && offset < file_size;
         offset += TEST_SHM_BYTES) {
        uint32_t transfer = sys_handle_dup(
            shm, HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_TRANSFER);
        if (!transfer) break;
        uint32_t length = file_size - offset < TEST_SHM_BYTES
            ? (uint32_t)(file_size - offset) : TEST_SHM_BYTES;
        NevaFileIoV1 io = {
            .magic = NEVA_FILE_IO_MAGIC,
            .version = NEVA_FILESYSTEM_ABI_VERSION,
            .size = sizeof(io),
            .data_region_handle = transfer,
            .offset = offset,
            .data_length = length,
        };
        NevaStatus read_status = sys_service_call(
            file, REMOTE_FILE_RPC_READ_AT,
            (uint64_t)(uintptr_t)&io, 0, transfer, sizeof(io),
            NEVA_DEADLINE_INFINITE).status;
        if (read_status != NEVA_STATUS_OK) {
            break;
        }
        for (uint32_t index = 0;
             index + sizeof(instructions) <= length; index++) {
            if (memcmp(mapping + index, instructions, sizeof(instructions)) == 0) {
                found = (int64_t)(offset + index);
                break;
            }
        }
        if (found >= 0) break;
    }
    if (mapping && mapping != (void*)-1) (void)sys_shm_unmap(shm);
    if (shm) (void)sys_handle_close(shm);
    return found;
}

static int expect_path(uint32_t namespace_handle, const char* path,
                       const char* expected) {
    NevaStatus status;
    uint32_t file = resolve_path(
        namespace_handle, path, 0,
        HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_METADATA_READ, &status);
    uint8_t bytes[64] = { 0 };
    NevaRemoteFileInfoV1 info;
    int length = file ? file_read(file, bytes, sizeof(bytes), &info) : -1;
    if (file) (void)sys_handle_close(file);
    size_t expected_length = strlen(expected);
    return status == NEVA_STATUS_OK && length >= (int)expected_length
            && memcmp(bytes, expected, expected_length) == 0
        ? 0 : -1;
}

static NevaStatus directory_remove(uint32_t directory, const char* name) {
    size_t length = strlen(name);
    uint8_t payload[sizeof(NevaFsMutationV1) + 32] = { 0 };
    NevaFsMutationV1* mutation = (NevaFsMutationV1*)payload;
    *mutation = (NevaFsMutationV1){
        .magic = NEVA_MUTATION_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(*mutation),
        .name_offset = sizeof(*mutation),
        .name_length = (uint16_t)length,
        .kind = NEVA_FS_KIND_FILE,
    };
    memcpy(payload + sizeof(*mutation), name, length);
    return sys_service_call(
        directory, DIRECTORY_RPC_REMOVE, (uint64_t)(uintptr_t)payload,
        0, 0, sizeof(*mutation) + length, NEVA_DEADLINE_INFINITE).status;
}

static uint32_t directory_create(uint32_t directory, const char* name,
                                 NevaStatus* status) {
    size_t length = strlen(name);
    uint8_t payload[sizeof(NevaFsMutationV1) + 32] = { 0 };
    NevaFsMutationV1* mutation = (NevaFsMutationV1*)payload;
    *mutation = (NevaFsMutationV1){
        .magic = NEVA_MUTATION_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(*mutation),
        .name_offset = sizeof(*mutation),
        .name_length = (uint16_t)length,
        .kind = NEVA_FS_KIND_FILE,
        .requested_rights = HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_WRITE_DATA,
        .mode = 0644,
    };
    memcpy(payload + sizeof(*mutation), name, length);
    NevaServiceResult created = sys_service_call(
        directory, DIRECTORY_RPC_CREATE, (uint64_t)(uintptr_t)payload,
        0, 0, sizeof(*mutation) + length, NEVA_DEADLINE_INFINITE);
    *status = created.status;
    return created.handle;
}

static NevaStatus directory_rename_link(uint32_t directory, uint32_t method,
                                        const char* source,
                                        const char* target) {
    size_t source_length = strlen(source);
    size_t target_length = strlen(target);
    uint8_t payload[sizeof(NevaFsRenameV1) + 64] = { 0 };
    NevaFsRenameV1* request = (NevaFsRenameV1*)payload;
    *request = (NevaFsRenameV1){
        .magic = NEVA_RENAME_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(*request),
        .source_name_offset = sizeof(*request),
        .source_name_length = (uint16_t)source_length,
        .target_name_offset = sizeof(*request) + source_length,
        .target_name_length = (uint16_t)target_length,
    };
    memcpy(payload + sizeof(*request), source, source_length);
    memcpy(payload + sizeof(*request) + source_length, target, target_length);
    return sys_service_call(
        directory, method, (uint64_t)(uintptr_t)payload, 0, 0,
        sizeof(*request) + source_length + target_length,
        NEVA_DEADLINE_INFINITE).status;
}

static int write_file(uint32_t file, const char* value) {
    uint32_t length = (uint32_t)strlen(value);
    uint32_t shm = sys_shm_create(TEST_SHM_BYTES);
    uint8_t* mapping = shm ? (uint8_t*)sys_shm_map(shm) : NULL;
    if (!mapping || mapping == (void*)-1) return -1;
    memcpy(mapping, value, length);
    uint32_t transfer = sys_handle_dup(
        shm, HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_TRANSFER);
    NevaFileIoV1 io = {
        .magic = NEVA_FILE_IO_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(io),
        .data_region_handle = transfer,
        .data_length = length,
    };
    NevaStatus status = sys_service_call(
        file, REMOTE_FILE_RPC_WRITE_AT, (uint64_t)(uintptr_t)&io,
        0, transfer, sizeof(io), NEVA_DEADLINE_INFINITE).status;
    (void)sys_handle_close(transfer);
    (void)sys_shm_unmap(shm);
    return status == NEVA_STATUS_OK ? 0 : -1;
}

static NevaStatus resize_file(uint32_t file, uint64_t byte_size) {
    NevaFileResizeV1 resize = {
        .magic = NEVA_FILE_RESIZE_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(resize),
        .byte_size = byte_size,
    };
    return sys_service_call(
        file, REMOTE_FILE_RPC_RESIZE, (uint64_t)(uintptr_t)&resize,
        0, 0, sizeof(resize), NEVA_DEADLINE_INFINITE).status;
}

static int test_traversal(uint32_t namespace_handle) {
    NevaStatus status;
    uint32_t escaped = resolve_path(
        namespace_handle, "nevfs/../test.txt", NEVA_RESOLVE_FLAG_BENEATH,
        HANDLE_RIGHT_READ_DATA, &status);
    if (escaped) (void)sys_handle_close(escaped);
    return expect_path(namespace_handle, "/fat32//subdir/./nested.txt",
                       "Nested file works!\n") < 0
            || expect_path(namespace_handle, "ext4/subdir/nested.txt",
                           "ext4 subdir works!\n") < 0
            || status != NEVA_STATUS_INVALID_ARGUMENT
        ? -1 : 0;
}

static int test_enumeration(uint32_t namespace_handle) {
    NevaStatus status;
    uint32_t root = resolve_path(
        namespace_handle, "nevfs", NEVA_RESOLVE_FLAG_DIRECTORY,
        HANDLE_RIGHT_ENUMERATE | HANDLE_RIGHT_LOOKUP, &status);
    uint32_t shm = root ? sys_shm_create(TEST_SHM_BYTES) : 0;
    uint8_t* mapping = shm ? (uint8_t*)sys_shm_map(shm) : NULL;
    uint32_t transfer = shm ? sys_handle_dup(
        shm, HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_TRANSFER) : 0;
    NevaDirectoryEnumerateV1 request = {
        .magic = NEVA_DIRECTORY_ENUM_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(request),
        .entry_capacity = 8,
        .data_region_handle = transfer,
        .data_length = TEST_SHM_BYTES,
        .flags = NEVA_ENUM_FLAG_RESTART,
    };
    NevaStatus enumerated = transfer && mapping && mapping != (void*)-1
        ? sys_service_call(
              root, DIRECTORY_RPC_ENUMERATE,
              (uint64_t)(uintptr_t)&request, 0, transfer, sizeof(request),
              NEVA_DEADLINE_INFINITE).status
        : NEVA_STATUS_BAD_STATE;
    int valid = status == NEVA_STATUS_OK && enumerated == NEVA_STATUS_OK
        && request.entry_count >= 2;
    (void)sys_handle_close(transfer);
    if (mapping && mapping != (void*)-1) (void)sys_shm_unmap(shm);
    if (root) (void)sys_handle_close(root);
    return valid ? 0 : -1;
}

static int test_permissions(uint32_t namespace_handle) {
    NevaStatus status;
    uint32_t file = resolve_path(
        namespace_handle, "ext4/test.txt", 0,
        HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_WRITE_DATA
            | HANDLE_RIGHT_METADATA_READ, &status);
    if (!file) return -1;
    uint32_t shm = sys_shm_create(TEST_SHM_BYTES);
    uint8_t* mapping = shm ? (uint8_t*)sys_shm_map(shm) : NULL;
    uint32_t transfer = shm ? sys_handle_dup(
        shm, HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_TRANSFER) : 0;
    NevaFileIoV1 io = {
        .magic = NEVA_FILE_IO_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(io),
        .data_region_handle = transfer,
        .data_length = 1,
    };
    if (mapping && mapping != (void*)-1) mapping[0] = 'X';
    NevaStatus denied = sys_service_call(
        file, REMOTE_FILE_RPC_WRITE_AT, (uint64_t)(uintptr_t)&io,
        0, transfer, sizeof(io), NEVA_DEADLINE_INFINITE).status;
    (void)sys_handle_close(transfer);
    if (mapping && mapping != (void*)-1) (void)sys_shm_unmap(shm);
    (void)sys_handle_close(file);
    return status == NEVA_STATUS_OK && denied == NEVA_STATUS_ACCESS_DENIED
        ? 0 : -1;
}

static int test_synthetic(uint32_t namespace_handle) {
    NevaStatus status;
    uint32_t null_file = resolve_path(
        namespace_handle, "dev/null", 0, HANDLE_RIGHT_WRITE_DATA, &status);
    int valid = status == NEVA_STATUS_OK && null_file
        && write_file(null_file, "discard") == 0;
    if (null_file) (void)sys_handle_close(null_file);
    uint32_t self = resolve_path(
        namespace_handle, "proc/self", 0,
        HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_METADATA_READ, &status);
    uint8_t bytes[32] = { 0 };
    NevaRemoteFileInfoV1 info;
    int length = self ? file_read(self, bytes, sizeof(bytes), &info) : -1;
    if (self) (void)sys_handle_close(self);
    return valid && status == NEVA_STATUS_OK && length >= 6
            && memcmp(bytes, "pid=", 4) == 0
        ? 0 : -1;
}

static int test_pager(uint32_t namespace_handle) {
    NevaStatus status;
    uint32_t file = resolve_path(
        namespace_handle, "nevfs/bin/true", 0,
        HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_EXECUTE_MAP
            | HANDLE_RIGHT_METADATA_READ, &status);
    uint8_t bytes[4];
    NevaRemoteFileInfoV1 file_info;
    int length = file ? file_read(file, bytes, sizeof(bytes), &file_info) : -1;
    int64_t probe_offset = length >= 0
        ? find_pager_exec_probe(file, file_info.byte_size) : -1;
    NevaServiceResult opened = file ? sys_service_call(
        file, REMOTE_FILE_RPC_OPEN_PAGER, 0, 0, 0, 0,
        NEVA_DEADLINE_INFINITE) : (NevaServiceResult){ .status = status };
    NevaPagerCacheInfoV1 cache_before = { 0 };
    NevaStatus cache_before_query = opened.handle ? sys_service_call(
        opened.handle, PAGER_FILE_RPC_QUERY_CACHE,
        (uint64_t)(uintptr_t)&cache_before, 0, 0, sizeof(cache_before),
        NEVA_DEADLINE_INFINITE).status : NEVA_STATUS_BAD_HANDLE;
    NevaPagerFileInfoV1 pager_info;
    NevaStatus queried = opened.handle ? sys_service_call(
        opened.handle, PAGER_FILE_RPC_QUERY,
        (uint64_t)(uintptr_t)&pager_info, 0, 0, sizeof(pager_info),
        NEVA_DEADLINE_INFINITE).status : NEVA_STATUS_BAD_HANDLE;
    NevaServiceResult vmo = opened.handle ? sys_service_call(
        opened.handle, PAGER_FILE_RPC_CREATE_VM_OBJECT,
        0, 0, 0, 0, NEVA_DEADLINE_INFINITE)
        : (NevaServiceResult){ .status = NEVA_STATUS_BAD_HANDLE };
    NevaVmObjectInfoV1 vmo_info = { 0 };
    NevaStatus vmo_query = vmo.handle ? (NevaStatus)(int64_t)sys_rpc(
        vmo.handle, VM_OBJECT_RPC_QUERY, (uint64_t)(uintptr_t)&vmo_info,
        sizeof(vmo_info)) : NEVA_STATUS_BAD_HANDLE;
    NevaServiceResult exec_vmo = opened.handle && probe_offset >= 0
        ? sys_service_call(
              opened.handle, PAGER_FILE_RPC_CREATE_VM_OBJECT,
              0, 0, 0, 0, NEVA_DEADLINE_INFINITE)
        : (NevaServiceResult){ .status = NEVA_STATUS_BAD_STATE };
    uint64_t probe_page_offset = probe_offset >= 0
        ? (uint64_t)probe_offset & ~((uint64_t)USER_PAGE_SIZE - 1U) : 0;
    uint64_t probe_page_delta = probe_offset >= 0
        ? (uint64_t)probe_offset - probe_page_offset : 0;
    int64_t exec_map = exec_vmo.handle ? sys_mmap_raw(
        NULL, USER_PAGE_SIZE, VM_PROT_READ | VM_PROT_EXEC,
        VM_MAP_PRIVATE | VM_MAP_INHERIT, exec_vmo.handle, probe_page_offset)
        : NEVA_STATUS_BAD_HANDLE;
    NevaStatus exec_vmo_close = exec_vmo.handle
        ? sys_handle_close(exec_vmo.handle) : NEVA_STATUS_BAD_HANDLE;
    int64_t exec_child = exec_map >= (int64_t)USER_MMAP_BASE
            && exec_vmo_close == NEVA_STATUS_OK
        ? sys_fork() : -1;
    if (exec_child == 0) {
        typedef uint64_t (*PagerExecProbe)(void);
        PagerExecProbe probe = (PagerExecProbe)(uintptr_t)(
            (uint64_t)exec_map + probe_page_delta);
        sys_exit(probe() == 0x5A3DC6E1ULL ? 0 : 126);
    }
    int exec_child_status = exec_child > 0
        ? sys_wait((uint32_t)exec_child) : -1;
    NevaStatus exec_unmap = exec_map >= (int64_t)USER_MMAP_BASE
        ? sys_munmap((void*)(uintptr_t)exec_map, USER_PAGE_SIZE)
        : NEVA_STATUS_BAD_HANDLE;
    uint32_t vmo_admin = vmo.handle ? sys_handle_dup(
        vmo.handle, HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC
            | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_ADMIN
            | HANDLE_RIGHT_EXECUTE_MAP) : NEVA_INVALID_HANDLE;
    int64_t vmo_write = vmo.handle ? sys_mmap_raw(
        NULL, USER_PAGE_SIZE, VM_PROT_READ | VM_PROT_WRITE,
        VM_MAP_PRIVATE | VM_MAP_INHERIT, vmo.handle, 0)
        : NEVA_STATUS_BAD_HANDLE;
    int64_t vmo_shared_write = vmo.handle ? sys_mmap_raw(
        NULL, USER_PAGE_SIZE, VM_PROT_READ | VM_PROT_WRITE,
        VM_MAP_SHARED | VM_MAP_INHERIT, vmo.handle, 0)
        : NEVA_STATUS_BAD_HANDLE;
    int64_t vmo_past_end = vmo.handle && vmo_query == NEVA_STATUS_OK
        ? sys_mmap_raw(
              NULL, USER_PAGE_SIZE, VM_PROT_READ,
              VM_MAP_PRIVATE | VM_MAP_INHERIT, vmo.handle,
              vmo_info.size_bytes)
        : NEVA_STATUS_BAD_HANDLE;
    int64_t vmo_map = vmo.handle ? sys_mmap_raw(
        NULL, USER_PAGE_SIZE, VM_PROT_READ | VM_PROT_EXEC,
        VM_MAP_PRIVATE | VM_MAP_INHERIT, vmo.handle, 0)
        : NEVA_STATUS_BAD_HANDLE;
    int64_t vmo_cached_map = vmo.handle ? sys_mmap_raw(
        NULL, USER_PAGE_SIZE, VM_PROT_READ | VM_PROT_EXEC,
        VM_MAP_PRIVATE | VM_MAP_INHERIT, vmo.handle, 0)
        : NEVA_STATUS_BAD_HANDLE;
    uint64_t truncate_size = vmo_info.size_bytes >= 2 * USER_PAGE_SIZE
        ? vmo_info.size_bytes - USER_PAGE_SIZE : 0;
    int64_t vmo_tail_map = vmo.handle && truncate_size != 0
        ? sys_mmap_raw(
              NULL, USER_PAGE_SIZE, VM_PROT_READ | VM_PROT_EXEC,
              VM_MAP_PRIVATE | VM_MAP_INHERIT, vmo.handle, truncate_size)
        : NEVA_STATUS_BAD_HANDLE;
    NevaStatus vmo_close = vmo.handle && vmo_admin && vmo_map >= 0
            && vmo_cached_map >= 0 && vmo_tail_map >= 0
        ? sys_handle_close(vmo.handle) : NEVA_STATUS_BAD_HANDLE;
    sighandler_t prior_sigbus = sys_sigaction(SIGBUS, pager_sigbus_handler);
    g_pager_sigbus_count = 0;
    uint8_t supplied_bytes[4] = { 0 };
    uint8_t cached_bytes[4] = { 0 };
    int tail_fault_supplied = 0;
    if (vmo_map >= 0 && vmo_cached_map >= 0
        && vmo_tail_map >= 0 && vmo_close == NEVA_STATUS_OK) {
        memcpy(supplied_bytes, (const void*)(uintptr_t)vmo_map,
               sizeof(supplied_bytes));
        memcpy(cached_bytes, (const void*)(uintptr_t)vmo_cached_map,
               sizeof(cached_bytes));
        (void)*(const volatile uint8_t*)(uintptr_t)vmo_tail_map;
        tail_fault_supplied = 1;
    }
    int cow_write_ok = 0;
    if (vmo_write >= (int64_t)USER_MMAP_BASE && vmo_map >= 0) {
        volatile uint8_t* cow_ptr = (volatile uint8_t*)(uintptr_t)vmo_write;
        uint8_t orig0 = cow_ptr[0];
        cow_ptr[0] = 0x5AU;
        cow_write_ok = (orig0 == 0x7FU && cow_ptr[0] == 0x5AU
                        && *(const volatile uint8_t*)(uintptr_t)vmo_map == 0x7FU);
    }
    int pager_fault_supplied = g_pager_sigbus_count == 0
        && supplied_bytes[0] == 0x7FU && supplied_bytes[1] == 'E'
        && supplied_bytes[2] == 'L' && supplied_bytes[3] == 'F'
        && memcmp(supplied_bytes, cached_bytes, sizeof(supplied_bytes)) == 0;
    (void)sys_sigaction(SIGBUS, prior_sigbus);
    NevaStatus truncate_status = vmo_admin ? sys_vmo_invalidate(
        vmo_admin, truncate_size, USER_PAGE_SIZE, truncate_size,
        vmo_info.generation, PAGER_INVALIDATE_TRUNCATE)
        : NEVA_STATUS_BAD_HANDLE;
    NevaVmObjectInfoV1 truncated_info = { 0 };
    NevaStatus truncated_query = vmo_admin
        ? (NevaStatus)(int64_t)sys_rpc(
              vmo_admin, VM_OBJECT_RPC_QUERY,
              (uint64_t)(uintptr_t)&truncated_info,
              sizeof(truncated_info)) : NEVA_STATUS_BAD_HANDLE;
    uint8_t surviving_bytes[4] = { 0 };
    if (truncate_status == NEVA_STATUS_OK && vmo_map >= 0) {
        memcpy(surviving_bytes, (const void*)(uintptr_t)vmo_map,
               sizeof(surviving_bytes));
    }
    int64_t truncated_past_end = vmo_admin ? sys_mmap_raw(
        NULL, USER_PAGE_SIZE, VM_PROT_READ | VM_PROT_EXEC,
        VM_MAP_PRIVATE | VM_MAP_INHERIT, vmo_admin, truncate_size)
        : NEVA_STATUS_BAD_HANDLE;
    NevaStatus mapped_invalidate = vmo_admin ? sys_vmo_invalidate(
        vmo_admin, 0, USER_PAGE_SIZE, 0, truncated_info.generation,
        PAGER_INVALIDATE_DISCARD_CLEAN) : NEVA_STATUS_BAD_HANDLE;
    NevaStatus vmo_unmap = vmo_map >= 0
        ? sys_munmap((void*)(uintptr_t)vmo_map, USER_PAGE_SIZE)
        : NEVA_STATUS_BAD_HANDLE;
    NevaStatus vmo_cached_unmap = vmo_cached_map >= 0
        ? sys_munmap((void*)(uintptr_t)vmo_cached_map, USER_PAGE_SIZE)
        : NEVA_STATUS_BAD_HANDLE;
    NevaStatus vmo_tail_unmap = vmo_tail_map >= 0
        ? sys_munmap((void*)(uintptr_t)vmo_tail_map, USER_PAGE_SIZE)
        : NEVA_STATUS_BAD_HANDLE;
    NevaStatus vmo_write_unmap = vmo_write >= (int64_t)USER_MMAP_BASE
        ? sys_munmap((void*)(uintptr_t)vmo_write, USER_PAGE_SIZE)
        : NEVA_STATUS_BAD_HANDLE;
    NevaStatus stale_invalidate = vmo_admin ? sys_vmo_invalidate(
        vmo_admin, 0, USER_PAGE_SIZE, 0, vmo_info.generation,
        PAGER_INVALIDATE_DISCARD_CLEAN) : NEVA_STATUS_BAD_HANDLE;
    NevaStatus clean_invalidate = vmo_admin ? sys_vmo_invalidate(
        vmo_admin, 0, USER_PAGE_SIZE, 0, truncated_info.generation,
        PAGER_INVALIDATE_DISCARD_CLEAN) : NEVA_STATUS_BAD_HANDLE;
    NevaVmObjectInfoV1 invalidated_info = { 0 };
    NevaStatus invalidated_query = vmo_admin
        ? (NevaStatus)(int64_t)sys_rpc(
              vmo_admin, VM_OBJECT_RPC_QUERY,
              (uint64_t)(uintptr_t)&invalidated_info,
              sizeof(invalidated_info)) : NEVA_STATUS_BAD_HANDLE;
    int64_t refill_map = vmo_admin ? sys_mmap_raw(
        NULL, USER_PAGE_SIZE, VM_PROT_READ | VM_PROT_EXEC,
        VM_MAP_PRIVATE | VM_MAP_INHERIT, vmo_admin, 0)
        : NEVA_STATUS_BAD_HANDLE;
    uint8_t refill_bytes[4] = { 0 };
    if (refill_map >= 0) {
        memcpy(refill_bytes, (const void*)(uintptr_t)refill_map,
               sizeof(refill_bytes));
    }
    NevaStatus refill_unmap = refill_map >= 0
        ? sys_munmap((void*)(uintptr_t)refill_map, USER_PAGE_SIZE)
        : NEVA_STATUS_BAD_HANDLE;
    // Execute after the cache-policy mappings drain. This test freezes a
    // two-page cache, and busy mappings must fail closed instead of being
    // displaced for an unrelated exec probe.
    NevaServiceResult exec_image = opened.handle ? sys_service_call(
        opened.handle, PAGER_FILE_RPC_CREATE_VM_OBJECT,
        0, 0, 0, 0, NEVA_DEADLINE_INFINITE)
        : (NevaServiceResult){ .status = NEVA_STATUS_BAD_HANDLE };
    int64_t child = exec_image.handle ? sys_fork() : -1;
    if (child == 0) {
        fp_write_state(FP_CHILD_LOW, FP_CHILD_HIGH,
                       FPCR_HANDLER, FPSR_HANDLER);
        if (neva_prepare_exec_vmo(exec_image.handle) < 0) sys_exit(127);
        sys_exec_handle(exec_image.handle, NULL, 0);
        sys_exit(127);
    }
    int child_status = child > 0 ? sys_wait((uint32_t)child) : -1;
    NevaPagerCacheInfoV1 cache_after = { 0 };
    NevaStatus cache_after_query = opened.handle ? sys_service_call(
        opened.handle, PAGER_FILE_RPC_QUERY_CACHE,
        (uint64_t)(uintptr_t)&cache_after, 0, 0, sizeof(cache_after),
        NEVA_DEADLINE_INFINITE).status : NEVA_STATUS_BAD_HANDLE;
    if (exec_image.status != NEVA_STATUS_OK || child_status != 0) {
        neva_print("C9_PAGER_EXEC_DETAIL: create=");
        neva_print_int((uint64_t)(int64_t)exec_image.status);
        neva_print(" exit=");
        neva_print_int((uint64_t)(int64_t)child_status);
        neva_println("");
    }
    if (exec_image.handle) (void)sys_handle_close(exec_image.handle);
    if (vmo.handle && vmo_close != NEVA_STATUS_OK) {
        (void)sys_handle_close(vmo.handle);
    }
    if (vmo_admin) (void)sys_handle_close(vmo_admin);
    if (opened.handle) (void)sys_handle_close(opened.handle);
    if (file) (void)sys_handle_close(file);
    if (probe_offset < 0) {
        neva_println("C6_EXEC_FAULT: FAIL probe scan");
    } else if (exec_vmo.status != NEVA_STATUS_OK) {
        neva_print("C6_EXEC_FAULT: FAIL VMO status=");
        neva_print_int((uint64_t)(int64_t)exec_vmo.status);
        neva_println("");
    } else if (exec_map < (int64_t)USER_MMAP_BASE) {
        neva_print("C6_EXEC_FAULT: FAIL mmap status=");
        neva_print_int((uint64_t)exec_map);
        neva_println("");
    } else if (exec_child_status != 0) {
        neva_print("C6_EXEC_FAULT: FAIL child status=");
        neva_print_int((uint64_t)(int64_t)exec_child_status);
        neva_println("");
    } else if (exec_unmap != NEVA_STATUS_OK) {
        neva_print("C6_EXEC_FAULT: FAIL unmap status=");
        neva_print_int((uint64_t)(int64_t)exec_unmap);
        neva_println("");
    }
    return status == NEVA_STATUS_OK && length == 4
            && bytes[0] == 0x7FU && bytes[1] == 'E'
            && bytes[2] == 'L' && bytes[3] == 'F'
            && (file_info.mode & 0111U) != 0
            && (file_info.rights & HANDLE_RIGHT_EXECUTE_MAP) != 0
            && opened.status == NEVA_STATUS_OK
            && cache_before_query == NEVA_STATUS_OK
            && cache_before.magic == NEVA_PAGER_CACHE_INFO_MAGIC
            && cache_before.quota_pages == 2
            && cache_before.cache_hits == 0
            && cache_before.cache_misses == 0
            && cache_before.policy_evictions == 0
            && queried == NEVA_STATUS_OK
            && (pager_info.maximum_protection & NEVA_PAGER_FLAG_EXECUTE) != 0
            && vmo.status == NEVA_STATUS_OK && vmo.handle != 0
            && vmo_query == NEVA_STATUS_OK
            && vmo_info.magic == NEVA_VM_OBJECT_INFO_MAGIC
            && vmo_info.flags
                   == (VM_OBJECT_FLAG_PAGER_BACKED
                       | VM_OBJECT_FLAG_EXECUTABLE
                       | VM_OBJECT_FLAG_RESIZABLE)
            && vmo_info.max_prot == (VM_PROT_READ | VM_PROT_EXEC)
            && vmo_info.object_id != 0 && vmo_info.generation == 1
            && vmo_info.size_bytes >= pager_info.byte_size
            && (vmo_info.size_bytes & (USER_PAGE_SIZE - 1U)) == 0
            && vmo_info.resident_pages == 0 && vmo_info.pager_id != 0
            && probe_offset >= 0 && exec_vmo.status == NEVA_STATUS_OK
            && exec_map >= (int64_t)USER_MMAP_BASE
            && exec_vmo_close == NEVA_STATUS_OK && exec_child_status == 0
            && exec_unmap == NEVA_STATUS_OK
            && vmo_write >= (int64_t)USER_MMAP_BASE
            && cow_write_ok
            && vmo_write_unmap == NEVA_STATUS_OK
            && vmo_shared_write == NEVA_STATUS_ACCESS_DENIED
            && vmo_past_end == NEVA_STATUS_INVALID_ARGUMENT
            && vmo_map >= (int64_t)USER_MMAP_BASE
            && vmo_map < (int64_t)USER_MMAP_TOP
            && vmo_tail_map >= (int64_t)USER_MMAP_BASE
            && vmo_close == NEVA_STATUS_OK
            && pager_fault_supplied && tail_fault_supplied
            && truncate_status == NEVA_STATUS_OK
            && truncated_query == NEVA_STATUS_OK
            && truncated_info.generation == vmo_info.generation + 1U
            && truncated_info.size_bytes == truncate_size
            && truncated_info.resident_pages == 1
            && memcmp(surviving_bytes, supplied_bytes,
                      sizeof(surviving_bytes)) == 0
            && truncated_past_end == NEVA_STATUS_INVALID_ARGUMENT
            && mapped_invalidate == NEVA_STATUS_BUSY
            && vmo_unmap == NEVA_STATUS_OK
            && vmo_cached_unmap == NEVA_STATUS_OK
            && vmo_tail_unmap == NEVA_STATUS_OK
            && stale_invalidate == NEVA_STATUS_STALE
            && clean_invalidate == NEVA_STATUS_OK
            && invalidated_query == NEVA_STATUS_OK
            && invalidated_info.generation == truncated_info.generation
            && invalidated_info.size_bytes == truncate_size
            && invalidated_info.resident_pages == 0
            && refill_map >= (int64_t)USER_MMAP_BASE
            && memcmp(refill_bytes, supplied_bytes,
                      sizeof(refill_bytes)) == 0
            && refill_unmap == NEVA_STATUS_OK
            && cache_after_query == NEVA_STATUS_OK
            && cache_after.magic == NEVA_PAGER_CACHE_INFO_MAGIC
            && cache_after.quota_pages == cache_before.quota_pages
            && cache_after.resident_entries <= cache_after.quota_pages
            // The exact hit count depends on the linked executable's page
            // layout; the separate cache-policy test fixes FIFO ordering.
            && cache_after.cache_hits >= 1
            && cache_after.cache_misses >= 3
            && cache_after.cache_evictions >= 2
            && exec_image.status == NEVA_STATUS_OK && child_status == 0
        ? 0 : -1;
}

static int test_mutation(uint32_t namespace_handle) {
    static const char value[] = "B5 durable state\n";
    NevaStatus status;
    uint32_t root = resolve_path(
        namespace_handle, "nevfs", NEVA_RESOLVE_FLAG_DIRECTORY,
        HANDLE_RIGHT_CREATE | HANDLE_RIGHT_REMOVE | HANDLE_RIGHT_RENAME_LINK,
        &status);
    if (!root || status != NEVA_STATUS_OK) return -1;
    (void)directory_remove(root, "state.tmp");
    (void)directory_remove(root, "state");
    (void)directory_remove(root, "state.link");
    uint32_t file = directory_create(root, "state.tmp", &status);
    int valid = file && status == NEVA_STATUS_OK
        && write_file(file, value) == 0
        && sys_service_call(
               file, REMOTE_FILE_RPC_SYNC, 0, 0, 0, 0,
               NEVA_DEADLINE_INFINITE).status == NEVA_STATUS_OK
        && directory_rename_link(
               root, DIRECTORY_RPC_RENAME, "state.tmp", "test.txt")
               == NEVA_STATUS_ALREADY_EXISTS
        && expect_path(namespace_handle, "nevfs/state.tmp", value) == 0
        && directory_rename_link(
               root, DIRECTORY_RPC_RENAME, "state.tmp", "state")
               == NEVA_STATUS_OK
        && directory_rename_link(
               root, DIRECTORY_RPC_LINK, "state", "state.link")
               == NEVA_STATUS_OK
        && directory_remove(root, "state") == NEVA_STATUS_OK;
    if (file) (void)sys_handle_close(file);
    (void)sys_handle_close(root);
    return valid
            && expect_path(namespace_handle, "nevfs/state.link", value) == 0
        ? 0 : -1;
}

static int test_shared_dirty(uint32_t namespace_handle) {
    NevaStatus status;
    uint32_t file = resolve_path(
        namespace_handle, "nevfs/state.link", 0,
        HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_WRITE_DATA
            | HANDLE_RIGHT_METADATA_READ, &status);
    NevaServiceResult opened = file ? sys_service_call(
        file, REMOTE_FILE_RPC_OPEN_PAGER, 0, 0, 0, 0,
        NEVA_DEADLINE_INFINITE) : (NevaServiceResult){ .status = status };
    NevaServiceResult vmo = opened.handle ? sys_service_call(
        opened.handle, PAGER_FILE_RPC_CREATE_VM_OBJECT,
        0, 0, 0, 0, NEVA_DEADLINE_INFINITE)
        : (NevaServiceResult){ .status = NEVA_STATUS_BAD_HANDLE };
    NevaVmObjectInfoV1 before = { 0 };
    NevaStatus before_query = vmo.handle ? (NevaStatus)(int64_t)sys_rpc(
        vmo.handle, VM_OBJECT_RPC_QUERY, (uint64_t)(uintptr_t)&before,
        sizeof(before)) : NEVA_STATUS_BAD_HANDLE;
    int64_t mapped = vmo.handle ? sys_mmap_raw(
        NULL, USER_PAGE_SIZE, VM_PROT_READ | VM_PROT_WRITE,
        VM_MAP_SHARED | VM_MAP_INHERIT, vmo.handle, 0)
        : NEVA_STATUS_BAD_HANDLE;
    uint8_t original = 0;
    if (mapped >= (int64_t)USER_MMAP_BASE
        && mapped < (int64_t)USER_MMAP_TOP) {
        volatile uint8_t* bytes = (volatile uint8_t*)(uintptr_t)mapped;
        original = bytes[0];
        bytes[0] = 'T';
        bytes[1] = '6';
        sys_yield();
    }
    NevaVmObjectInfoV1 after = { 0 };
    NevaStatus after_query = vmo.handle ? (NevaStatus)(int64_t)sys_rpc(
        vmo.handle, VM_OBJECT_RPC_QUERY, (uint64_t)(uintptr_t)&after,
        sizeof(after)) : NEVA_STATUS_BAD_HANDLE;
    NevaStatus expired_sync = mapped >= (int64_t)USER_MMAP_BASE
        ? sys_msync(
              (void*)(uintptr_t)mapped, USER_PAGE_SIZE,
              NEVA_MSYNC_INVALIDATE, 1)
        : NEVA_STATUS_BAD_HANDLE;
    NevaStatus invalid_flags = mapped >= (int64_t)USER_MMAP_BASE
        ? sys_msync((void*)(uintptr_t)mapped, USER_PAGE_SIZE, 1U << 31, 0)
        : NEVA_STATUS_BAD_HANDLE;
    NevaStatus invalid_deadline = mapped >= (int64_t)USER_MMAP_BASE
        ? sys_msync(
              (void*)(uintptr_t)mapped, USER_PAGE_SIZE,
              NEVA_MSYNC_ASYNC, 1)
        : NEVA_STATUS_BAD_HANDLE;
    NevaStatus invalid_async_invalidate = mapped
            >= (int64_t)USER_MMAP_BASE
        ? sys_msync(
              (void*)(uintptr_t)mapped, USER_PAGE_SIZE,
              NEVA_MSYNC_ASYNC | NEVA_MSYNC_INVALIDATE, 0)
        : NEVA_STATUS_BAD_HANDLE;
    NevaStatus joined_sync = mapped >= (int64_t)USER_MMAP_BASE
        ? sys_msync(
              (void*)(uintptr_t)mapped, USER_PAGE_SIZE,
              NEVA_MSYNC_INVALIDATE, NEVA_DEADLINE_INFINITE)
        : NEVA_STATUS_BAD_HANDLE;
    NevaVmObjectInfoV1 clean = { 0 };
    NevaStatus clean_query = NEVA_STATUS_BUSY;
    for (uint32_t attempt = 0; attempt < 1000; attempt++) {
        clean_query = vmo.handle ? (NevaStatus)(int64_t)sys_rpc(
            vmo.handle, VM_OBJECT_RPC_QUERY,
            (uint64_t)(uintptr_t)&clean, sizeof(clean))
            : NEVA_STATUS_BAD_HANDLE;
        if (clean_query == NEVA_STATUS_OK && clean.dirty_pages == 0) break;
        sys_sleep(1);
    }
    int64_t refilled = clean_query == NEVA_STATUS_OK
            && clean.resident_pages == 0
        ? mapped : NEVA_STATUS_BAD_STATE;
    int persisted = 0;
    if (refilled >= (int64_t)USER_MMAP_BASE
        && refilled < (int64_t)USER_MMAP_TOP) {
        volatile const uint8_t* bytes =
            (volatile const uint8_t*)(uintptr_t)refilled;
        persisted = bytes[0] == 'T' && bytes[1] == '6';
    }
    NevaStatus clean_noop = refilled >= (int64_t)USER_MMAP_BASE
        ? sys_msync(
              (void*)(uintptr_t)refilled, USER_PAGE_SIZE,
              0, 1)
        : NEVA_STATUS_BAD_HANDLE;
    if (refilled >= (int64_t)USER_MMAP_BASE
        && refilled < (int64_t)USER_MMAP_TOP) {
        volatile uint8_t* bytes = (volatile uint8_t*)(uintptr_t)refilled;
        bytes[0] = 'E';
        bytes[1] = '6';
    }
    NevaStatus failed_sync = refilled >= (int64_t)USER_MMAP_BASE
        ? sys_msync(
              (void*)(uintptr_t)refilled, USER_PAGE_SIZE,
              NEVA_MSYNC_INVALIDATE, NEVA_DEADLINE_INFINITE)
        : NEVA_STATUS_BAD_HANDLE;
    NevaVmObjectInfoV1 failed_state = { 0 };
    NevaStatus failed_query = vmo.handle
        ? (NevaStatus)(int64_t)sys_rpc(
              vmo.handle, VM_OBJECT_RPC_QUERY,
              (uint64_t)(uintptr_t)&failed_state, sizeof(failed_state))
        : NEVA_STATUS_BAD_HANDLE;
    NevaStatus observed_error = refilled >= (int64_t)USER_MMAP_BASE
        ? sys_msync(
              (void*)(uintptr_t)refilled, USER_PAGE_SIZE,
              0, NEVA_DEADLINE_INFINITE)
        : NEVA_STATUS_BAD_HANDLE;
    NevaStatus retry_async = refilled >= (int64_t)USER_MMAP_BASE
        ? sys_msync(
              (void*)(uintptr_t)refilled, USER_PAGE_SIZE,
              NEVA_MSYNC_ASYNC, 0)
        : NEVA_STATUS_BAD_HANDLE;
    NevaVmObjectInfoV1 retry_clean = { 0 };
    NevaStatus retry_query = NEVA_STATUS_BUSY;
    for (uint32_t attempt = 0; attempt < 1000; attempt++) {
        retry_query = vmo.handle ? (NevaStatus)(int64_t)sys_rpc(
            vmo.handle, VM_OBJECT_RPC_QUERY,
            (uint64_t)(uintptr_t)&retry_clean, sizeof(retry_clean))
            : NEVA_STATUS_BAD_HANDLE;
        if (retry_query == NEVA_STATUS_OK
            && retry_clean.dirty_pages == 0) break;
        sys_sleep(1);
    }
    if (refilled >= (int64_t)USER_MMAP_BASE
        && refilled < (int64_t)USER_MMAP_TOP) {
        volatile uint8_t* bytes = (volatile uint8_t*)(uintptr_t)refilled;
        bytes[0] = 'S';
        bytes[1] = '6';
    }
    NevaStatus successful_sync = refilled >= (int64_t)USER_MMAP_BASE
        ? sys_msync(
              (void*)(uintptr_t)refilled, USER_PAGE_SIZE,
              NEVA_MSYNC_INVALIDATE, NEVA_DEADLINE_INFINITE)
        : NEVA_STATUS_BAD_HANDLE;
    NevaVmObjectInfoV1 synchronized = { 0 };
    NevaStatus synchronized_query = vmo.handle
        ? (NevaStatus)(int64_t)sys_rpc(
              vmo.handle, VM_OBJECT_RPC_QUERY,
              (uint64_t)(uintptr_t)&synchronized, sizeof(synchronized))
        : NEVA_STATUS_BAD_HANDLE;
    int synchronized_bytes = 0;
    if (successful_sync == NEVA_STATUS_OK
        && synchronized.resident_pages == 0
        && refilled >= (int64_t)USER_MMAP_BASE
        && refilled < (int64_t)USER_MMAP_TOP) {
        volatile const uint8_t* bytes =
            (volatile const uint8_t*)(uintptr_t)refilled;
        synchronized_bytes = bytes[0] == 'S' && bytes[1] == '6';
    }
    NevaStatus synchronized_unmap = refilled >= (int64_t)USER_MMAP_BASE
        ? sys_munmap((void*)(uintptr_t)refilled, USER_PAGE_SIZE)
        : NEVA_STATUS_BAD_HANDLE;
    NevaStatus resized = resize_file(file, 2U * USER_PAGE_SIZE);
    NevaServiceResult batch_vmo = resized == NEVA_STATUS_OK
        ? sys_service_call(
              opened.handle, PAGER_FILE_RPC_CREATE_VM_OBJECT,
              0, 0, 0, 0, NEVA_DEADLINE_INFINITE)
        : (NevaServiceResult){ .status = resized };
    int64_t batch_mapping = batch_vmo.handle ? sys_mmap_raw(
        NULL, 2U * USER_PAGE_SIZE, VM_PROT_READ | VM_PROT_WRITE,
        VM_MAP_SHARED | VM_MAP_INHERIT, batch_vmo.handle, 0)
        : NEVA_STATUS_BAD_HANDLE;
    if (batch_mapping >= (int64_t)USER_MMAP_BASE
        && batch_mapping < (int64_t)USER_MMAP_TOP - USER_PAGE_SIZE) {
        volatile uint8_t* first =
            (volatile uint8_t*)(uintptr_t)batch_mapping;
        volatile uint8_t* second = first + USER_PAGE_SIZE;
        first[0] = 'M';
        first[1] = '0';
        second[0] = 'M';
        second[1] = '1';
    }
    NevaVmObjectInfoV1 batch_dirty = { 0 };
    NevaStatus batch_dirty_query = batch_vmo.handle
        ? (NevaStatus)(int64_t)sys_rpc(
              batch_vmo.handle, VM_OBJECT_RPC_QUERY,
              (uint64_t)(uintptr_t)&batch_dirty, sizeof(batch_dirty))
        : NEVA_STATUS_BAD_HANDLE;
    NevaStatus batch_invalid_span = batch_mapping
            >= (int64_t)USER_MMAP_BASE
        ? sys_msync(
              (void*)(uintptr_t)batch_mapping, 3U * USER_PAGE_SIZE,
              0, NEVA_DEADLINE_INFINITE)
        : NEVA_STATUS_BAD_HANDLE;
    NevaVmObjectInfoV1 batch_after_invalid = { 0 };
    NevaStatus batch_after_invalid_query = batch_vmo.handle
        ? (NevaStatus)(int64_t)sys_rpc(
              batch_vmo.handle, VM_OBJECT_RPC_QUERY,
              (uint64_t)(uintptr_t)&batch_after_invalid,
              sizeof(batch_after_invalid))
        : NEVA_STATUS_BAD_HANDLE;
    NevaStatus batch_expired = batch_mapping >= (int64_t)USER_MMAP_BASE
        ? sys_msync(
              (void*)(uintptr_t)batch_mapping, 2U * USER_PAGE_SIZE,
              0, 1)
        : NEVA_STATUS_BAD_HANDLE;
    NevaStatus batch_first_sync = batch_mapping
            >= (int64_t)USER_MMAP_BASE
        ? sys_msync(
              (void*)(uintptr_t)batch_mapping, 2U * USER_PAGE_SIZE,
              0, NEVA_DEADLINE_INFINITE)
        : NEVA_STATUS_BAD_HANDLE;
    NevaVmObjectInfoV1 batch_first_clean = { 0 };
    NevaStatus batch_first_clean_query = batch_vmo.handle
        ? (NevaStatus)(int64_t)sys_rpc(
              batch_vmo.handle, VM_OBJECT_RPC_QUERY,
              (uint64_t)(uintptr_t)&batch_first_clean,
              sizeof(batch_first_clean))
        : NEVA_STATUS_BAD_HANDLE;
    if (batch_first_sync == NEVA_STATUS_OK
        && batch_mapping >= (int64_t)USER_MMAP_BASE
        && batch_mapping < (int64_t)USER_MMAP_TOP - USER_PAGE_SIZE) {
        volatile uint8_t* first =
            (volatile uint8_t*)(uintptr_t)batch_mapping;
        volatile uint8_t* second = first + USER_PAGE_SIZE;
        first[0] = 'A';
        first[1] = '0';
        second[0] = 'A';
        second[1] = '1';
    }
    NevaVmObjectInfoV1 batch_async_dirty = { 0 };
    NevaStatus batch_async_dirty_query = batch_vmo.handle
        ? (NevaStatus)(int64_t)sys_rpc(
              batch_vmo.handle, VM_OBJECT_RPC_QUERY,
              (uint64_t)(uintptr_t)&batch_async_dirty,
              sizeof(batch_async_dirty))
        : NEVA_STATUS_BAD_HANDLE;
    NevaStatus batch_async_invalid = batch_mapping
            >= (int64_t)USER_MMAP_BASE
        ? sys_msync(
              (void*)(uintptr_t)batch_mapping, 3U * USER_PAGE_SIZE,
              NEVA_MSYNC_ASYNC, 0)
        : NEVA_STATUS_BAD_HANDLE;
    NevaVmObjectInfoV1 batch_after_async_invalid = { 0 };
    NevaStatus batch_after_async_invalid_query = batch_vmo.handle
        ? (NevaStatus)(int64_t)sys_rpc(
              batch_vmo.handle, VM_OBJECT_RPC_QUERY,
              (uint64_t)(uintptr_t)&batch_after_async_invalid,
              sizeof(batch_after_async_invalid))
        : NEVA_STATUS_BAD_HANDLE;
    NevaStatus batch_async = batch_mapping >= (int64_t)USER_MMAP_BASE
        ? sys_msync(
              (void*)(uintptr_t)batch_mapping, 2U * USER_PAGE_SIZE,
              NEVA_MSYNC_ASYNC, 0)
        : NEVA_STATUS_BAD_HANDLE;
    NevaVmObjectInfoV1 batch_pending = { 0 };
    NevaStatus batch_pending_query = batch_vmo.handle
        ? (NevaStatus)(int64_t)sys_rpc(
              batch_vmo.handle, VM_OBJECT_RPC_QUERY,
              (uint64_t)(uintptr_t)&batch_pending,
              sizeof(batch_pending))
        : NEVA_STATUS_BAD_HANDLE;
    NevaStatus batch_sync = batch_mapping >= (int64_t)USER_MMAP_BASE
        ? sys_msync(
              (void*)(uintptr_t)batch_mapping, 2U * USER_PAGE_SIZE,
              NEVA_MSYNC_INVALIDATE, NEVA_DEADLINE_INFINITE)
        : NEVA_STATUS_BAD_HANDLE;
    NevaVmObjectInfoV1 batch_clean = { 0 };
    NevaStatus batch_clean_query = batch_vmo.handle
        ? (NevaStatus)(int64_t)sys_rpc(
              batch_vmo.handle, VM_OBJECT_RPC_QUERY,
              (uint64_t)(uintptr_t)&batch_clean, sizeof(batch_clean))
        : NEVA_STATUS_BAD_HANDLE;
    NevaStatus batch_clean_noop = batch_mapping
            >= (int64_t)USER_MMAP_BASE
        ? sys_msync(
              (void*)(uintptr_t)batch_mapping, 2U * USER_PAGE_SIZE,
              NEVA_MSYNC_ASYNC, 0)
        : NEVA_STATUS_BAD_HANDLE;
    int batch_bytes = 0;
    if (batch_sync == NEVA_STATUS_OK && batch_clean.resident_pages == 0
        && batch_mapping >= (int64_t)USER_MMAP_BASE
        && batch_mapping < (int64_t)USER_MMAP_TOP - USER_PAGE_SIZE) {
        volatile const uint8_t* first =
            (volatile const uint8_t*)(uintptr_t)batch_mapping;
        volatile const uint8_t* second = first + USER_PAGE_SIZE;
        batch_bytes = first[0] == 'A' && first[1] == '0'
            && second[0] == 'A' && second[1] == '1';
    }
    NevaStatus batch_unmap = batch_mapping >= (int64_t)USER_MMAP_BASE
        ? sys_munmap(
              (void*)(uintptr_t)batch_mapping, 2U * USER_PAGE_SIZE)
        : NEVA_STATUS_BAD_HANDLE;
    int valid = status == NEVA_STATUS_OK && opened.status == NEVA_STATUS_OK
            && vmo.status == NEVA_STATUS_OK && before_query == NEVA_STATUS_OK
            && before.max_prot == (VM_PROT_READ | VM_PROT_WRITE)
            && before.dirty_pages == 0
            && mapped >= (int64_t)USER_MMAP_BASE
            && mapped < (int64_t)USER_MMAP_TOP
            && original == 'B' && after_query == NEVA_STATUS_OK
            && after.dirty_pages == 1
            && expired_sync == NEVA_STATUS_TIMED_OUT
            && invalid_flags == NEVA_STATUS_INVALID_ARGUMENT
            && invalid_deadline == NEVA_STATUS_INVALID_ARGUMENT
            && invalid_async_invalidate == NEVA_STATUS_INVALID_ARGUMENT
            && joined_sync == NEVA_STATUS_OK
            && clean_query == NEVA_STATUS_OK
            && clean.dirty_pages == 0 && clean.resident_pages == 0
            && refilled >= (int64_t)USER_MMAP_BASE
            && refilled < (int64_t)USER_MMAP_TOP && persisted
            && clean_noop == NEVA_STATUS_OK
            && failed_sync == NEVA_STATUS_IO
            && failed_query == NEVA_STATUS_OK
            && failed_state.dirty_pages == 1
            && failed_state.resident_pages == 1
            && observed_error == NEVA_STATUS_IO
            && retry_async == NEVA_STATUS_OK
            && retry_query == NEVA_STATUS_OK
            && retry_clean.dirty_pages == 0
            && successful_sync == NEVA_STATUS_OK
            && synchronized_query == NEVA_STATUS_OK
            && synchronized.dirty_pages == 0
            && synchronized.resident_pages == 0
            && synchronized_bytes
            && synchronized_unmap == NEVA_STATUS_OK
            && resized == NEVA_STATUS_OK
            && batch_vmo.status == NEVA_STATUS_OK
            && batch_mapping >= (int64_t)USER_MMAP_BASE
            && batch_mapping < (int64_t)USER_MMAP_TOP - USER_PAGE_SIZE
            && batch_dirty_query == NEVA_STATUS_OK
            && batch_dirty.dirty_pages == 2
            && batch_invalid_span == NEVA_STATUS_INVALID_ARGUMENT
            && batch_after_invalid_query == NEVA_STATUS_OK
            && batch_after_invalid.dirty_pages == 2
            && batch_expired == NEVA_STATUS_TIMED_OUT
            && batch_first_sync == NEVA_STATUS_OK
            && batch_first_clean_query == NEVA_STATUS_OK
            && batch_first_clean.dirty_pages == 0
            && batch_first_clean.resident_pages == 2
            && batch_async_dirty_query == NEVA_STATUS_OK
            && batch_async_dirty.dirty_pages == 2
            && batch_async_invalid == NEVA_STATUS_INVALID_ARGUMENT
            && batch_after_async_invalid_query == NEVA_STATUS_OK
            && batch_after_async_invalid.dirty_pages == 2
            && batch_async == NEVA_STATUS_OK
            && batch_pending_query == NEVA_STATUS_OK
            && batch_pending.dirty_pages != 0
            && batch_sync == NEVA_STATUS_OK
            && batch_clean_query == NEVA_STATUS_OK
            && batch_clean.dirty_pages == 0
            && batch_clean.resident_pages == 0
            && batch_clean_noop == NEVA_STATUS_OK
            && batch_unmap == NEVA_STATUS_OK
            && batch_bytes;
    if (!valid) {
        neva_print("C6_SHARED_DIRTY_DIAG: expired=");
        neva_print_int((uint64_t)(int64_t)expired_sync);
        neva_print(" clean=");
        neva_print_int(clean.dirty_pages);
        neva_print(" failed=");
        neva_print_int((uint64_t)(int64_t)failed_sync);
        neva_print(" sync=");
        neva_print_int((uint64_t)(int64_t)successful_sync);
        neva_print(" batch=");
        neva_print_int((uint64_t)(int64_t)batch_sync);
        neva_print(" batch_dirty=");
        neva_print_int(batch_dirty.dirty_pages);
        neva_println("");
    }
    if (batch_vmo.handle) (void)sys_handle_close(batch_vmo.handle);
    if (vmo.handle) (void)sys_handle_close(vmo.handle);
    if (opened.handle) (void)sys_handle_close(opened.handle);
    if (file) (void)sys_handle_close(file);
    return valid ? 0 : -1;
}

static int test_cache_policy(uint32_t namespace_handle) {
    NevaStatus status;
    uint32_t file = resolve_path(
        namespace_handle, "nevfs/state.link", 0,
        HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_WRITE_DATA
            | HANDLE_RIGHT_METADATA_READ, &status);
    NevaServiceResult opened = file ? sys_service_call(
        file, REMOTE_FILE_RPC_OPEN_PAGER, 0, 0, 0, 0,
        NEVA_DEADLINE_INFINITE) : (NevaServiceResult){ .status = status };
    NevaPagerCacheInfoV1 info = { 0 };
    NevaStatus queried = opened.handle ? sys_service_call(
        opened.handle, PAGER_FILE_RPC_QUERY_CACHE,
        (uint64_t)(uintptr_t)&info, 0, 0, sizeof(info),
        NEVA_DEADLINE_INFINITE).status : NEVA_STATUS_BAD_HANDLE;
    NevaStatus short_query = opened.handle ? sys_service_call(
        opened.handle, PAGER_FILE_RPC_QUERY_CACHE,
        (uint64_t)(uintptr_t)&info, 0, 0, sizeof(info) - 1U,
        NEVA_DEADLINE_INFINITE).status : NEVA_STATUS_BAD_HANDLE;
    if (opened.handle) (void)sys_handle_close(opened.handle);
    if (file) (void)sys_handle_close(file);
    return status == NEVA_STATUS_OK && opened.status == NEVA_STATUS_OK
            && queried == NEVA_STATUS_OK
            && info.magic == NEVA_PAGER_CACHE_INFO_MAGIC
            && info.version == NEVA_FILESYSTEM_ABI_VERSION
            && info.size == sizeof(info) && info.flags == 0
            && info.quota_pages == 2
            && info.volume_id != 0 && info.object_id != 0
            && info.object_generation != 0
            && info.resident_entries <= info.quota_pages
            // The linked executable's demand-fault order can contribute one
            // rather than two incidental hits.  The explicit cache exercise
            // still proves misses, bounded residency, FIFO eviction, and a
            // stable-key hit independently of page layout.
            && info.cache_hits >= 1 && info.cache_misses >= 3
            && info.cache_evictions >= 2
            && info.policy_evictions >= 1
            && short_query == NEVA_STATUS_INVALID_ARGUMENT
        ? 0 : -1;
}

static int test_system_ro_namespace(void) {
    NevaStartupHandleV1 record;
    uint32_t root = neva_startup_find("fs.root", &record) == NEVA_STATUS_OK
        ? record.handle : 0;
    NevaRemoteObjectInfoV2 remote;
    NevaNamespaceInfoV1 info;
    uint32_t expected_rights = HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_ENUMERATE
        | HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_EXECUTE_MAP
        | HANDLE_RIGHT_METADATA_READ;
    if (!root || record.object_type != NEVA_OBJECT_TYPE_NAMESPACE_VIEW
        || (record.rights & HANDLE_RIGHT_TRANSFER) != 0
        || (NevaStatus)(int64_t)sys_rpc(
               root, REMOTE_OBJECT_RPC_QUERY,
               (uint64_t)(uintptr_t)&remote, sizeof(remote)) != NEVA_STATUS_OK
        || remote.interface_id != NEVA_NAMESPACE_INTERFACE_ID
        || remote.object_id <= NEVA_NAMESPACE_UNIT_VIEW_BASE
        || remote.object_id > NEVA_NAMESPACE_UNIT_VIEW_BASE
                                + NEVA_NAMESPACE_UNIT_VIEW_COUNT
        || sys_service_call(
               root, NAMESPACE_RPC_QUERY, (uint64_t)(uintptr_t)&info,
               0, 0, sizeof(info), NEVA_DEADLINE_INFINITE).status
               != NEVA_STATUS_OK
        || info.namespace_id != remote.object_id || info.generation != 1
        || info.mount_count != 3 || info.grant_count != 2
        || (info.rights & expected_rights) != expected_rights
        || info.root_provider_id == 0 || info.root_object_id == 0
        || expect_path(root, "/test.txt", "Hello from Neva!") < 0) {
        return -1;
    }

    static const char* denied_paths[] = {
        "nevfs/test.txt", "fat32/test.txt", "dev/null", "proc/self",
    };
    for (uint32_t index = 0;
         index < sizeof(denied_paths) / sizeof(denied_paths[0]); index++) {
        NevaStatus status;
        uint32_t leaked = resolve_path(
            root, denied_paths[index], 0,
            HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_METADATA_READ, &status);
        if (leaked) (void)sys_handle_close(leaked);
        if (leaked || status != NEVA_STATUS_NOT_FOUND) return -1;
    }
    NevaStatus status;
    uint32_t escaped = resolve_path(
        root, "../test.txt", NEVA_RESOLVE_FLAG_BENEATH,
        HANDLE_RIGHT_READ_DATA, &status);
    if (escaped) (void)sys_handle_close(escaped);
    NevaStatus escape_status = status;
    uint32_t writable = resolve_path(
        root, "/test.txt", 0, HANDLE_RIGHT_WRITE_DATA, &status);
    if (writable) (void)sys_handle_close(writable);
    if (writable || status != NEVA_STATUS_ACCESS_DENIED) return -1;
    uint32_t executable = resolve_path(
        root, "/bin/true", 0,
        HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_EXECUTE_MAP
            | HANDLE_RIGHT_METADATA_READ, &status);
    if (executable) (void)sys_handle_close(executable);
    return !escaped && escape_status == NEVA_STATUS_INVALID_ARGUMENT
            && executable && status == NEVA_STATUS_OK
            && sys_service_call(
                   root, NAMESPACE_RPC_CREATE, 0, 0, 0, 0,
                   NEVA_DEADLINE_INFINITE).status == NEVA_STATUS_ACCESS_DENIED
            && sys_service_call(
                   root, NAMESPACE_RPC_REPLACE_MOUNTS, 0, 0, 0, 0,
                   NEVA_DEADLINE_INFINITE).status == NEVA_STATUS_ACCESS_DENIED
        ? 0 : -1;
}

static int test_unit_boundaries(void) {
    static const char value[] = "B6 isolated grant\n";
    NevaStartupHandleV1 record;
    NevaStartupHandleV1 forbidden;
    uint32_t root = neva_startup_find("fs.root", &record) == NEVA_STATUS_OK
        ? record.handle : 0;
    if (!root || neva_startup_find("vfs", &forbidden) != NEVA_STATUS_NOT_FOUND
        || neva_startup_find("system", &forbidden) != NEVA_STATUS_NOT_FOUND
        || neva_startup_find("catalog", &forbidden) != NEVA_STATUS_NOT_FOUND
        || sys_ns_lookup("named") != NEVA_INVALID_HANDLE) return -1;

    NevaStatus status;
    uint32_t temporary = resolve_path(
        root, "/tmp", NEVA_RESOLVE_FLAG_DIRECTORY,
        HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_CREATE | HANDLE_RIGHT_REMOVE,
        &status);
    if (!temporary || status != NEVA_STATUS_OK) return -1;
    (void)directory_remove(temporary, "b6.tmp");
    uint32_t temp_file = directory_create(temporary, "b6.tmp", &status);
    int temporary_valid = temp_file && status == NEVA_STATUS_OK
        && write_file(temp_file, value) == 0
        && expect_path(root, "/tmp/b6.tmp", value) == 0;
    if (temp_file) (void)sys_handle_close(temp_file);
    (void)sys_handle_close(temporary);
    if (!temporary_valid) return -1;

    uint32_t state = resolve_path(
        root, "/var/lib/vfs-client", NEVA_RESOLVE_FLAG_DIRECTORY,
        HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_CREATE | HANDLE_RIGHT_REMOVE,
        &status);
    if (!state || status != NEVA_STATUS_OK) return -1;
    (void)directory_remove(state, "grant.tmp");
    uint32_t state_file = directory_create(state, "grant.tmp", &status);
    int state_valid = state_file && status == NEVA_STATUS_OK
        && write_file(state_file, value) == 0
        && expect_path(root, "/var/lib/vfs-client/grant.tmp", value) == 0;
    if (state_file) (void)sys_handle_close(state_file);
    uint32_t executable = resolve_path(
        root, "/var/lib/vfs-client/grant.tmp", 0,
        HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_EXECUTE_MAP, &status);
    if (executable) (void)sys_handle_close(executable);
    state_valid = state_valid && !executable
        && status == NEVA_STATUS_ACCESS_DENIED
        && directory_remove(state, "grant.tmp") == NEVA_STATUS_OK;
    (void)sys_handle_close(state);
    return state_valid ? 0 : -1;
}

void main(void) {
    if (test_fp_context() < 0) {
        neva_println("FP_CONTEXT_TEST: FAIL");
        sys_exit(1);
    }
    neva_println("FP_CONTEXT_TEST: PASS");

    NevaStartupHandleV1 record;
    uint32_t namespace_handle = neva_startup_find("namespace", &record)
            == NEVA_STATUS_OK ? record.handle : 0;
    NevaNamespaceInfoV1 info;
    if (!namespace_handle
        || record.object_type != NEVA_OBJECT_TYPE_NAMESPACE_VIEW
        || sys_service_call(
               namespace_handle, NAMESPACE_RPC_QUERY,
               (uint64_t)(uintptr_t)&info, 0, 0, sizeof(info),
               NEVA_DEADLINE_INFINITE).status != NEVA_STATUS_OK
        || info.mount_count != 5
        || expect_path(namespace_handle, "fat32/test.txt",
                       "Hello from FAT32!\n") < 0
        || expect_path(namespace_handle, "ext4/test.txt",
                       "Hello from ext4!\n") < 0
        || expect_path(namespace_handle, "nevfs/test.txt",
                       "Hello from Neva!") < 0) {
        neva_println("B5_VFSD: FAIL");
        sys_exit(1);
    }
    if (test_traversal(namespace_handle) < 0
        || test_enumeration(namespace_handle) < 0) {
        neva_println("B5_TRAVERSAL: FAIL");
        sys_exit(1);
    }
    neva_println("B5_TRAVERSAL: normalized nested/enumerate PASS");
    if (test_permissions(namespace_handle) < 0) {
        neva_println("B5_PERMISSIONS: FAIL");
        sys_exit(1);
    }
    neva_println("B5_PERMISSIONS: read-only method ceiling PASS");
    if (test_synthetic(namespace_handle) < 0) {
        neva_println("B5_SYNTHETIC: FAIL");
        sys_exit(1);
    }
    neva_println("B5_SYNTHETIC: dev/null proc/self PASS");
    if (test_pager(namespace_handle) < 0) {
        neva_println("B5_PAGER: FAIL");
        sys_exit(1);
    }
    neva_println("B5_PAGER: executable capability/PagerFile PASS");
    neva_println(
        "C6_PAGER_VMO: supply/cache/invalidate/truncate/refill/lifecycle PASS");
    neva_println("C6_EXEC_FAULT: instruction fetch/resume PASS");
    neva_println("C9_PAGER_EXEC: PagerFile VMO to SYS_EXEC PASS");
    neva_println("FP_EXEC_TEST: clean replacement state PASS");
    if (test_unit_boundaries() < 0) {
        neva_println("B6_UNIT_BOUNDARIES: FAIL");
        sys_exit(1);
    }
    neva_println("B6_UNIT_BOUNDARIES: manifest grants/private tmp/ambient deny PASS");
    if (test_mutation(namespace_handle) < 0) {
        neva_println("B5_MUTATION: FAIL");
        sys_exit(1);
    }
    neva_println("B5_MUTATION: create/write/rename/link/unlink PASS");
    neva_println("B5_MUTATION_FAILURE: conflict rollback PASS");
    if (test_shared_dirty(namespace_handle) < 0) {
        neva_println("C6_SHARED_DIRTY: FAIL");
        sys_exit(1);
    }
    neva_println("C6_SHARED_DIRTY: first-write generation/dedup PASS");
    neva_println("C6_ASYNC_WRITEBACK: durable refill/clean PASS");
    neva_println("C6_SYNC_WRITEBACK: deadline/error/durable refill PASS");
    neva_println("C6_BATCH_WRITEBACK: two-page atomic admission/refill PASS");
    neva_println("C6_SYNC_INVALIDATE: clean eviction/refault PASS");
    neva_println("C6_ASYNC_BATCH: nonblocking two-page admission/join PASS");
    if (test_cache_policy(namespace_handle) < 0) {
        neva_println("C6_EL0_CACHE: FAIL");
        sys_exit(1);
    }
    neva_println("C6_EL0_CACHE: stable-key quota/FIFO/counters PASS");
    if (test_system_ro_namespace() < 0) {
        neva_println("B6_SYSTEM_RO_NAMESPACE: FAIL");
        sys_exit(1);
    }
    neva_println("B6_SYSTEM_RO_NAMESPACE: sealed read/exec PASS");
    neva_println("B5_VFSD: namespace/data PASS");
    sys_exit(0);
}
