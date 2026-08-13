//
// su — authenticate through authd and apply a bound credential token
//

#include "libneva.h"

#define AUTH_LOGIN 1U

void main(int argc, char* argv[]) {
    const char* username = "root";
    if (argc > 1 && argv && argv[1]) username = argv[1];

    char password[128];
    neva_print("Password: ");
    neva_readline_mask(password, sizeof(password), '*');

    uint32_t auth = neva_service_resolve("auth");
    char request[160];
    size_t username_length = strlen(username);
    size_t password_length = strlen(password);
    size_t position = 0;
    if (auth == 0 || username_length == 0 || username_length >= 32
        || password_length >= 128
        || username_length + password_length + 2 > sizeof(request)) {
        neva_secure_clear(password, sizeof(password));
        neva_println("\nsu: authentication failed");
        return;
    }
    for (size_t i = 0; i <= username_length; i++) request[position++] = username[i];
    for (size_t i = 0; i <= password_length; i++) request[position++] = password[i];
    neva_secure_clear(password, sizeof(password));

    uint32_t token = 0;
    uint64_t result = sys_ipc_call_buf_handle(
        auth, AUTH_LOGIN, request, (uint32_t)position, 0, 0, &token);
    neva_secure_clear(request, sizeof(request));
    sys_handle_close(auth);
    if (result == (uint64_t)-1 || token == 0
        || sys_credential_apply(token) != 0) {
        if (token != 0) sys_handle_close(token);
        neva_println("\nsu: authentication failed");
        return;
    }

    neva_println("");
    neva_exec_path_compat("shell", NULL, 0);
    neva_println("su: failed to exec shell");
}
