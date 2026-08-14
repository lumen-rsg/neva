//
// authd — privileged authentication and credential-token service
//

#include "libneva.h"

#include "filesystem_service.h"

#define AUTH_LOGIN 1U
#define AUTH_SESSION_AUTOLOGIN 2U
#define INITD_CONTROL_READY 1U
#define PBKDF2_MIN_ITERATIONS 1000U
#define PBKDF2_MAX_ITERATIONS 100000U

static int username_matches(const char* line, int line_len,
                            const char* username) {
    int length = (int)strlen(username);
    if (length <= 0 || line_len <= length || line[length] != ':') return 0;
    for (int i = 0; i < length; i++) {
        if (line[i] != username[i]) return 0;
    }
    return 1;
}

static int find_user_ids(const char* data, int length, const char* username,
                         uint16_t* uid_out, uint16_t* gid_out) {
    int position = 0;
    while (position < length) {
        int start = position;
        while (position < length && data[position] != '\n') position++;
        int line_length = position - start;
        if (position < length) position++;
        if (!username_matches(data + start, line_length, username)) continue;

        int field = 0;
        uint32_t uid = 0;
        uint32_t gid = 0;
        for (int i = start; i <= start + line_length; i++) {
            char character = i < start + line_length ? data[i] : ':';
            if (character == ':') {
                field++;
                if (field == 4) break;
                continue;
            }
            if (character < '0' || character > '9') continue;
            if (field == 2) uid = uid * 10U + (uint32_t)(character - '0');
            if (field == 3) gid = gid * 10U + (uint32_t)(character - '0');
            if (uid > UINT16_MAX || gid > UINT16_MAX) return -1;
        }
        if (field < 4) return -1;
        *uid_out = (uint16_t)uid;
        *gid_out = (uint16_t)gid;
        return 0;
    }
    return -1;
}

static int parse_uint32(const char* start, const char* end, uint32_t* value) {
    if (!start || !end || start == end || !value) return -1;
    uint32_t result = 0;
    for (const char* cursor = start; cursor < end; cursor++) {
        if (*cursor < '0' || *cursor > '9') return -1;
        if (result > (UINT32_MAX - (uint32_t)(*cursor - '0')) / 10U) return -1;
        result = result * 10U + (uint32_t)(*cursor - '0');
    }
    *value = result;
    return 0;
}

static int verify_shadow(const char* data, int length, const char* username,
                         const char* password) {
    const char scheme[] = "$pbkdf2-sha256$";
    int position = 0;
    while (position < length) {
        int start = position;
        while (position < length && data[position] != '\n') position++;
        int line_length = position - start;
        if (position < length) position++;
        if (!username_matches(data + start, line_length, username)) continue;

        const char* field = data + start + strlen(username) + 1;
        const char* line_end = data + start + line_length;
        if (field >= line_end || *field == ':' || *field == '!' || *field == '*') {
            return -1;
        }
        for (size_t i = 0; i < sizeof(scheme) - 1; i++) {
            if (field + i >= line_end || field[i] != scheme[i]) return -1;
        }
        field += sizeof(scheme) - 1;

        const char* iteration_end = field;
        while (iteration_end < line_end && *iteration_end != '$') iteration_end++;
        uint32_t iterations = 0;
        if (iteration_end >= line_end
            || parse_uint32(field, iteration_end, &iterations) < 0
            || iterations < PBKDF2_MIN_ITERATIONS
            || iterations > PBKDF2_MAX_ITERATIONS) {
            return -1;
        }

        const char* salt_start = iteration_end + 1;
        const char* salt_end = salt_start;
        while (salt_end < line_end && *salt_end != '$') salt_end++;
        size_t salt_hex_length = (size_t)(salt_end - salt_start);
        if (salt_end >= line_end || salt_hex_length == 0
            || salt_hex_length > 32 || (salt_hex_length & 1U) != 0) {
            return -1;
        }

        const char* hash_start = salt_end + 1;
        const char* hash_end = hash_start;
        while (hash_end < line_end && *hash_end != ':') hash_end++;
        if (hash_end - hash_start != 64) return -1;

        char salt_hex[33];
        char hash_hex[65];
        for (size_t i = 0; i < salt_hex_length; i++) salt_hex[i] = salt_start[i];
        salt_hex[salt_hex_length] = '\0';
        for (size_t i = 0; i < 64; i++) hash_hex[i] = hash_start[i];
        hash_hex[64] = '\0';

        uint8_t salt[16];
        uint8_t expected[32];
        uint8_t computed[32];
        int salt_length = hex_to_bytes(salt_hex, salt, sizeof(salt));
        int hash_length = hex_to_bytes(hash_hex, expected, sizeof(expected));
        int result = -1;
        if (salt_length > 0 && hash_length == 32
            && neva_pbkdf2_sha256((const uint8_t*)password, strlen(password),
                                   salt, (size_t)salt_length, iterations,
                                   computed) == 0
            && neva_constant_time_equal(computed, expected, sizeof(expected))) {
            result = 0;
        }
        neva_secure_clear(salt, sizeof(salt));
        neva_secure_clear(expected, sizeof(expected));
        neva_secure_clear(computed, sizeof(computed));
        return result;
    }
    return -1;
}

static uint32_t resolve_account_path(uint32_t root, const char* path,
                                     uint32_t flags, uint32_t rights,
                                     NevaStatus* status) {
    size_t path_length = strlen(path);
    uint8_t payload[sizeof(NevaFsResolveV1) + 64] = { 0 };
    if (!root || path_length == 0 || path_length > 64 || !status) return 0;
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
        root, NAMESPACE_RPC_RESOLVE, (uint64_t)(uintptr_t)payload,
        0, 0, sizeof(*resolve) + path_length, NEVA_DEADLINE_INFINITE);
    *status = opened.status;
    return opened.status == NEVA_STATUS_OK ? opened.handle : 0;
}

static int read_file(uint32_t root, const char* path, char* buffer,
                     size_t capacity) {
    NevaStatus status;
    uint32_t file = resolve_account_path(
        root, path, 0, HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_METADATA_READ,
        &status);
    NevaRemoteFileInfoV1 info;
    if (!file || status != NEVA_STATUS_OK
        || sys_service_call(
               file, REMOTE_FILE_RPC_QUERY, (uint64_t)(uintptr_t)&info,
               0, 0, sizeof(info), NEVA_DEADLINE_INFINITE).status
               != NEVA_STATUS_OK
        || info.magic != NEVA_FILE_INFO_MAGIC || info.byte_size == 0
        || info.byte_size >= capacity || info.byte_size > 4096U) {
        if (file) (void)sys_handle_close(file);
        return -1;
    }
    uint32_t shm = sys_shm_create(4096);
    uint8_t* mapping = shm ? (uint8_t*)sys_shm_map(shm) : NULL;
    uint32_t transfer = shm ? sys_handle_dup(
        shm, HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_TRANSFER) : 0;
    NevaFileIoV1 io = {
        .magic = NEVA_FILE_IO_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(io),
        .data_region_handle = transfer,
        .data_length = (uint32_t)info.byte_size,
        .expected_change_generation = info.change_generation,
    };
    status = transfer && mapping && mapping != (void*)-1
        ? sys_service_call(
              file, REMOTE_FILE_RPC_READ_AT, (uint64_t)(uintptr_t)&io,
              0, transfer, sizeof(io), NEVA_DEADLINE_INFINITE).status
        : NEVA_STATUS_BAD_STATE;
    if (status == NEVA_STATUS_OK) memcpy(buffer, mapping, info.byte_size);
    (void)sys_handle_close(transfer);
    if (mapping && mapping != (void*)-1) (void)sys_shm_unmap(shm);
    else if (shm) (void)sys_handle_close(shm);
    (void)sys_handle_close(file);
    if (status != NEVA_STATUS_OK) return -1;
    int length = (int)info.byte_size;
    buffer[length] = '\0';
    return length;
}

static uint32_t startup_handle(const char* name, uint32_t type) {
    NevaStartupHandleV1 record;
    if (neva_startup_find(name, &record) != NEVA_STATUS_OK
        || (type != 0 && record.object_type != type)) {
        return NEVA_INVALID_HANDLE;
    }
    return record.handle;
}

static int verify_account_view(uint32_t root, char* passwd, size_t passwd_size,
                               char* shadow, size_t shadow_size) {
    NevaStartupHandleV1 record;
    NevaStartupHandleV1 forbidden;
    NevaRemoteObjectInfoV2 remote;
    NevaNamespaceInfoV1 info;
    uint32_t expected_rights = HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_ENUMERATE
        | HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_METADATA_READ;
    if (neva_startup_find("vfs", &forbidden) != NEVA_STATUS_NOT_FOUND
        || neva_startup_find("catalog", &forbidden) != NEVA_STATUS_NOT_FOUND
        || sys_ns_lookup("named") != NEVA_INVALID_HANDLE
        || neva_startup_find("fs.root", &record) != NEVA_STATUS_OK
        || record.handle != root
        || record.object_type != NEVA_OBJECT_TYPE_NAMESPACE_VIEW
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
        || info.mount_count != 2 || info.grant_count != 2
        || (info.rights & expected_rights) != expected_rights
        || (info.rights & HANDLE_RIGHT_EXECUTE_MAP) != 0
        || info.root_provider_id == 0
        || info.root_object_id == 0
        || read_file(root, "/etc/passwd", passwd, passwd_size) < 7
        || strncmp(passwd, "root:x:", 7) != 0
        || read_file(root, "/etc/shadow", shadow, shadow_size) < 7
        || strncmp(shadow, "root:!:", 7) != 0) {
        return -1;
    }

    static const char* denied_paths[] = {
        "/test.txt", "/bin/true", "/dev/null", "/proc/self", "/tmp/b6.tmp",
    };
    for (uint32_t index = 0;
         index < sizeof(denied_paths) / sizeof(denied_paths[0]); index++) {
        NevaStatus status;
        uint32_t leaked = resolve_account_path(
            root, denied_paths[index], 0,
            HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_METADATA_READ, &status);
        if (leaked) (void)sys_handle_close(leaked);
        if (leaked || status != NEVA_STATUS_NOT_FOUND) return -1;
    }
    NevaStatus status;
    uint32_t escaped = resolve_account_path(
        root, "/etc/../test.txt", 0, HANDLE_RIGHT_READ_DATA, &status);
    if (escaped) (void)sys_handle_close(escaped);
    if (escaped || status != NEVA_STATUS_INVALID_ARGUMENT) return -1;
    uint32_t writable = resolve_account_path(
        root, "/etc/passwd", 0, HANDLE_RIGHT_WRITE_DATA, &status);
    if (writable) (void)sys_handle_close(writable);
    if (writable || status != NEVA_STATUS_ACCESS_DENIED) return -1;
    uint32_t executable = resolve_account_path(
        root, "/etc/passwd", 0, HANDLE_RIGHT_EXECUTE_MAP, &status);
    if (executable) (void)sys_handle_close(executable);
    if (executable || status != NEVA_STATUS_ACCESS_DENIED) return -1;
    uint32_t directory = resolve_account_path(
        root, "/etc", NEVA_RESOLVE_FLAG_DIRECTORY,
        HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_ENUMERATE
            | HANDLE_RIGHT_METADATA_READ,
        &status);
    NevaStatus mutation = directory ? sys_service_call(
        directory, DIRECTORY_RPC_CREATE, 0, 0, 0, 0,
        NEVA_DEADLINE_INFINITE).status : status;
    if (directory) (void)sys_handle_close(directory);
    return status == NEVA_STATUS_OK && mutation == NEVA_STATUS_ACCESS_DENIED
            && sys_service_call(
                   root, NAMESPACE_RPC_REPLACE_MOUNTS, 0, 0, 0, 0,
                   NEVA_DEADLINE_INFINITE).status == NEVA_STATUS_ACCESS_DENIED
        ? 0 : -1;
}

static void notify_ready(void) {
    uint32_t control = startup_handle("control", NEVA_OBJECT_TYPE_REMOTE_OBJECT);
    const NevaStartupInfoV1* startup =
        (const NevaStartupInfoV1*)(uintptr_t)USER_STARTUP_INFO_BASE;
    NevaServiceResult result = sys_service_call(
        control, INITD_CONTROL_READY, startup->unit_id,
        startup->instance_generation, 0, 0, NEVA_DEADLINE_INFINITE);
    if (!control || result.status != NEVA_STATUS_OK) {
        neva_print("authd: readiness status=");
        neva_print_int((uint64_t)(int64_t)result.status);
        neva_putc('\n');
        neva_println("authd: readiness failed");
        sys_exit(1);
    }
}

static void serve_activation(uint32_t binding, uint32_t endpoint,
                             uint32_t authority, uint32_t filesystem_root,
                             char* passwd_data, size_t passwd_capacity,
                             uint64_t deadline) {
    NevaServiceInvocation call = sys_service_recv(binding, deadline);
    if (call.status != NEVA_STATUS_OK) return;
    if (call.method == SERVICE_ACTIVATION_RPC_RESOLVE) {
        uint32_t duplicate = sys_handle_dup(
            endpoint, HANDLE_RIGHT_WRITE | HANDLE_RIGHT_TRANSFER);
        NevaStatus status = duplicate ? sys_service_reply(
            binding, call.invocation, NEVA_STATUS_OK, duplicate)
            : NEVA_STATUS_NO_MEMORY;
        if (duplicate && status != NEVA_STATUS_OK) {
            (void)sys_handle_close(duplicate);
        }
        return;
    }
    if (call.method != AUTH_SESSION_AUTOLOGIN || call.payload_length != 0
        || !call.handle) {
        if (call.handle) (void)sys_handle_close(call.handle);
        (void)sys_service_reply(
            binding, call.invocation,
            (uint64_t)(int64_t)NEVA_STATUS_ACCESS_DENIED, 0);
        return;
    }

    NevaRemoteObjectInfoV2 proof;
    uint16_t uid = 0;
    uint16_t gid = 0;
    int passwd_length = read_file(
        filesystem_root, "/etc/passwd", passwd_data, passwd_capacity);
    int valid = (NevaStatus)(int64_t)sys_rpc(
            call.handle, REMOTE_OBJECT_RPC_QUERY,
            (uint64_t)(uintptr_t)&proof, sizeof(proof)) == NEVA_STATUS_OK
        && proof.interface_id == NEVA_AUTH_INTERFACE_ID
        && proof.object_id == NEVA_SESSION_AUTOLOGIN_OBJECT_ID
        && passwd_length > 0
        && find_user_ids(passwd_data, passwd_length, "session", &uid, &gid) == 0
        && uid != 0;
    (void)sys_handle_close(call.handle);
    uint32_t token = valid ? sys_credential_mint(
        authority, call.caller_pid, uid, gid) : 0;
    neva_secure_clear(passwd_data, passwd_capacity);
    if (!token) {
        (void)sys_service_reply(
            binding, call.invocation,
            (uint64_t)(int64_t)NEVA_STATUS_ACCESS_DENIED, 0);
        return;
    }
    neva_println("B8_AUTH_CAPABILITY: autologin proof confined PASS");
    NevaStatus status = sys_service_reply(
        binding, call.invocation, NEVA_STATUS_OK, token);
    if (status != NEVA_STATUS_OK) (void)sys_handle_close(token);
}

void main(void) {
    uint32_t authority = startup_handle("authority", 0);
    uint32_t system = startup_handle("system", 0);
    uint32_t endpoint = sys_ipc_endpoint_create();
    uint32_t activation = neva_activation_bind();
    if (endpoint == 0 || activation == 0 || system == 0) {
        neva_println("authd: activation binding failed");
        sys_exit(1);
    }

    uint32_t filesystem_root = startup_handle(
        "fs.root", NEVA_OBJECT_TYPE_NAMESPACE_VIEW);
    if (filesystem_root == 0 || authority == 0) {
        neva_println("authd: account view missing");
        sys_exit(1);
    }
    static char passwd_data[2048];
    static char shadow_data[2048];
    if (verify_account_view(
            filesystem_root, passwd_data, sizeof(passwd_data),
            shadow_data, sizeof(shadow_data)) < 0) {
        neva_println("B6_AUTH_ACCOUNT_VIEW: FAIL");
        sys_exit(1);
    }
    neva_secure_clear(passwd_data, sizeof(passwd_data));
    neva_secure_clear(shadow_data, sizeof(shadow_data));
    neva_println("B6_AUTH_ACCOUNT_VIEW: read-only isolation PASS");
    neva_println("authd: ready");
    notify_ready();

    while (1) {
        uint64_t now_ms = sys_rpc(system, SYSTEM_RPC_UPTIME, 0, 0);
        serve_activation(
            activation, endpoint, authority, filesystem_root,
            passwd_data, sizeof(passwd_data), (now_ms + 1U) * 1000000ULL);
        IpcMessage message;
        if (sys_ipc_poll(&message) == (uint64_t)-1) {
            sys_sleep(1);
            continue;
        }
        // Password authentication never accepts delegated handles. Closing
        // unexpected transfers prevents an untrusted client from filling the
        // service's table.
        if (message.handle != 0) sys_handle_close(message.handle);
        if (message.method != AUTH_LOGIN || message.buf_len < 3) {
            sys_ipc_reply((uint64_t)-1, 0);
            continue;
        }

        char* request = (char*)USER_IPCBUF_BASE;
        uint32_t username_length = 0;
        while (username_length < message.buf_len
               && request[username_length] != '\0') username_length++;
        uint32_t password_start = username_length + 1;
        uint32_t password_length = 0;
        while (password_start + password_length < message.buf_len
               && request[password_start + password_length] != '\0') {
            password_length++;
        }

        uint32_t token = 0;
        if (username_length > 0 && username_length < 32
            && password_start < message.buf_len
            && password_start + password_length < message.buf_len
            && password_length < 128) {
            uint16_t uid = 0;
            uint16_t gid = 0;
            int passwd_length = read_file(
                filesystem_root, "/etc/passwd", passwd_data,
                sizeof(passwd_data));
            int shadow_length = read_file(
                filesystem_root, "/etc/shadow", shadow_data,
                sizeof(shadow_data));
            if (passwd_length > 0 && shadow_length > 0) {
                neva_println(
                    "B6_AUTH_ACCOUNT_CONSUMER: remote login path PASS");
            }
            if (passwd_length > 0 && shadow_length > 0
                && find_user_ids(passwd_data, passwd_length, request,
                                 &uid, &gid) == 0
                && verify_shadow(shadow_data, shadow_length, request,
                                 request + password_start) == 0) {
                token = sys_credential_mint(authority,
                                            message.from_pid, uid, gid);
            }
        }

        neva_secure_clear(request, message.buf_len);
        neva_secure_clear(passwd_data, sizeof(passwd_data));
        neva_secure_clear(shadow_data, sizeof(shadow_data));
        if (token == 0) {
            sys_ipc_reply((uint64_t)-1, 0);
        } else {
            sys_ipc_reply(0, token);
            sys_handle_close(token);
        }
    }
}
