#include "libneva.h"

static int check_kdf(void) {
    static const uint8_t expected[32] = {
        0xAE, 0x4D, 0x0C, 0x95, 0xAF, 0x6B, 0x46, 0xD3,
        0x2D, 0x0A, 0xDF, 0xF9, 0x28, 0xF0, 0x6D, 0xD0,
        0x2A, 0x30, 0x3F, 0x8E, 0xF3, 0xC2, 0x51, 0xDF,
        0xD6, 0xE2, 0xD8, 0x5A, 0x95, 0x47, 0x4C, 0x43,
    };
    uint8_t output[32];
    if (neva_pbkdf2_sha256((const uint8_t*)"password", 8,
                            (const uint8_t*)"salt", 4, 2, output) < 0
        || !neva_constant_time_equal(output, expected, sizeof(expected))) {
        return -1;
    }
    output[17] ^= 1;
    return neva_constant_time_equal(output, expected, sizeof(expected)) ? -1 : 0;
}

static int check_shadow(void) {
    uint32_t vfs = neva_catalog_lookup("vfs");
    uint32_t shadow = (uint32_t)sys_rpc(
        vfs, VFS_RPC_OPEN, (uint64_t)"/etc/shadow", 0);
    if (shadow == 0) return -1;

    uint64_t stat = sys_rpc(shadow, FILE_RPC_STAT, 0, 0);
    char contents[64] = { 0 };
    int length = (int)sys_rpc(shadow, FILE_RPC_READ,
                              (uint64_t)contents, sizeof(contents) - 1);
    sys_rpc(shadow, FILE_RPC_CLOSE, 0, 0);
    return ((stat >> 32) & 0777U) == 0600U && length > 7
        && strncmp(contents, "root:!:", 7) == 0 ? 0 : -1;
}

static int check_endpoint_authority(void) {
    if (sys_ipc_call(1, 1, 0, 0, 0) != (uint64_t)-1
        || sys_credential_apply(1) != -1) {
        return -1;
    }

    uint64_t child = sys_spawn("authority_peer");
    if (child == (uint64_t)-1) return -1;
    IpcMessage message;
    if (sys_ipc_recv(&message) == (uint32_t)-1 || message.handle == 0) return -1;
    uint32_t peer_endpoint = message.handle;
    if (sys_ipc_reply(0, 0) < 0) return -1;

    // The child exits immediately after the reply. Whether the endpoint is
    // resolved before or after exit, peer death must complete with an error.
    uint64_t result = sys_ipc_call(peer_endpoint, 99, 0, 0, 0);
    int status = sys_wait((uint32_t)child);
    return result == (uint64_t)-1 && status == 0 ? 0 : -1;
}

static int check_locked_authentication(void) {
    uint32_t auth = neva_service_resolve("auth");
    if (auth == 0) return -1;

    char request[] = "root\0not-the-password";
    uint32_t token = 0;
    uint64_t result = sys_ipc_call_buf_handle(
        auth, 1, request, sizeof(request), 0, 0, &token);
    neva_secure_clear(request, sizeof(request));
    sys_handle_close(auth);
    if (token != 0) sys_handle_close(token);
    return result == (uint64_t)-1 && token == 0 ? 0 : -1;
}

void main(void) {
    if (check_kdf() == 0 && check_shadow() == 0
        && check_locked_authentication() == 0
        && check_endpoint_authority() == 0) {
        neva_println("AUTHORITY_TEST: PASS");
        sys_exit(0);
    }
    neva_println("AUTHORITY_TEST: FAIL");
    sys_exit(1);
}
