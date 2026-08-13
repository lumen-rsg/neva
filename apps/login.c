//
// login — authenticate through authd and apply a bound credential token
//

#include "libneva.h"

#define AUTH_LOGIN 1U

static int authenticate(const char* username, const char* password) {
    uint32_t auth = neva_service_resolve("auth");
    if (auth == 0) return -1;

    char request[160];
    size_t username_length = strlen(username);
    size_t password_length = strlen(password);
    if (username_length == 0 || username_length >= 32
        || password_length >= 128
        || username_length + password_length + 2 > sizeof(request)) {
        sys_handle_close(auth);
        return -1;
    }

    size_t position = 0;
    for (size_t i = 0; i <= username_length; i++) request[position++] = username[i];
    for (size_t i = 0; i <= password_length; i++) request[position++] = password[i];

    uint32_t token = 0;
    uint64_t result = sys_ipc_call_buf_handle(
        auth, AUTH_LOGIN, request, (uint32_t)position, 0, 0, &token);
    neva_secure_clear(request, sizeof(request));
    sys_handle_close(auth);
    if (result == (uint64_t)-1 || token == 0) return -1;

    result = (uint64_t)sys_credential_apply(token);
    if (result != 0) sys_handle_close(token);
    return result == 0 ? 0 : -1;
}

void main(void) {
    while (1) {
        char username[32];
        char password[128];
        neva_print("neva login: ");
        neva_readline(username, sizeof(username));
        if (username[0] == '\0') continue;

        neva_print("Password: ");
        neva_readline_mask(password, sizeof(password), '*');
        int result = authenticate(username, password);
        neva_secure_clear(password, sizeof(password));
        if (result < 0) {
            neva_println("Login incorrect");
            sys_sleep(1000);
            continue;
        }

        neva_print("login: welcome, ");
        neva_println(username);
        neva_exec_path_compat("shell", NULL, 0);
        neva_println("login: failed to exec shell");
    }
}
