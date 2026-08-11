//
// authd — privileged authentication and credential-token service
//

#include "libneva.h"

#define AUTH_LOGIN 1U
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

static int read_file(uint32_t vfs, const char* path, char* buffer,
                     size_t capacity) {
    uint32_t file = (uint32_t)sys_rpc(vfs, VFS_RPC_OPEN, (uint64_t)path, 0);
    if (file == 0) return -1;
    int length = (int)sys_rpc(file, FILE_RPC_READ, (uint64_t)buffer,
                              capacity - 1);
    sys_rpc(file, FILE_RPC_CLOSE, 0, 0);
    if (length <= 0 || (size_t)length >= capacity) return -1;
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

void main(void) {
    uint32_t authority = startup_handle("authority", 0);
    uint32_t system = startup_handle("system", 0);
    uint32_t endpoint = sys_ipc_endpoint_create();
    uint32_t activation = neva_activation_bind();
    if (endpoint == 0 || activation == 0 || system == 0) {
        neva_println("authd: activation binding failed");
        sys_exit(1);
    }

    uint32_t vfs = startup_handle("vfs", 0);
    if (vfs == 0 || authority == 0) {
        neva_println("authd: VFS discovery failed");
        sys_exit(1);
    }
    static char passwd_data[2048];
    static char shadow_data[2048];
    neva_println("authd: ready");
    notify_ready();

    while (1) {
        uint64_t now_ms = sys_rpc(system, SYSTEM_RPC_UPTIME, 0, 0);
        neva_activation_serve_once(
            activation, endpoint, (now_ms + 1U) * 1000000ULL);
        IpcMessage message;
        if (sys_ipc_poll(&message) == (uint64_t)-1) {
            sys_sleep(1);
            continue;
        }
        // Authentication never accepts delegated handles. Closing unexpected
        // transfers prevents an untrusted client from filling authd's table.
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
            int passwd_length = read_file(vfs, "/etc/passwd", passwd_data,
                                          sizeof(passwd_data));
            int shadow_length = read_file(vfs, "/etc/shadow", shadow_data,
                                          sizeof(shadow_data));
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
