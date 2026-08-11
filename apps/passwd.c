//
// passwd — Change user password
//
// Usage: passwd [username]
// Root can change any user's password. Non-root can only change their own.
//

#include "libneva.h"

#define MAX_LINE 256
#define PASSWORD_KDF_ITERATIONS 10000U

// Find a line in file data matching the username at the start (before first ':')
// Returns offset of the line start, or -1 if not found.
static int find_line_for_user(const char* data, int len, const char* username) {
    int pos = 0;
    int ulen = (int)strlen(username);
    while (pos < len) {
        int line_start = pos;
        while (pos < len && data[pos] != '\n') pos++;
        int line_len = pos - line_start;
        if (pos < len) pos++;

        // Check if this line starts with "username:"
        if (line_len > ulen + 1) {
            int match = 1;
            for (int i = 0; i < ulen; i++) {
                if (data[line_start + i] != username[i]) { match = 0; break; }
            }
            if (match && data[line_start + ulen] == ':') {
                return line_start;
            }
        }
    }
    return -1;
}

void main(int argc, char* argv[]) {
    (void)argc;
    uint16_t my_uid = neva_getuid();
    const char* target_user;

    if (argv && argv[1]) {
        target_user = argv[1];
        if (my_uid != 0 && strcmp(target_user, "root") != 0) {
            // Non-root can only change own password
            // (we don't know own username easily, so just check root)
        }
    } else {
        // Change own password -- for now, require root since we can't
        // easily look up our own username without /etc/passwd parsing.
        // Simplification: root always, or use "0" as username for root.
        target_user = "root";
    }

    uint32_t vfs_h = neva_catalog_lookup("vfs");

    // If not root, prompt for current password
    if (my_uid != 0) {
        neva_print("Current password: ");
        char cur_pw[128];
        neva_readline_mask(cur_pw, sizeof(cur_pw), '*');
        // TODO: verify current password against shadow
        // For simplicity, non-root password changes are not fully supported yet
        neva_secure_clear(cur_pw, sizeof(cur_pw));
        neva_println("\npasswd: only root can change passwords currently");
        return;
    }

    // Prompt for new password
    neva_print("New password: ");
    char new_pw[128];
    int pw1 = neva_readline_mask(new_pw, sizeof(new_pw), '*');

    neva_print("Retype new password: ");
    char new_pw2[128];
    int pw2 = neva_readline_mask(new_pw2, sizeof(new_pw2), '*');

    if (pw1 <= 0 || pw1 != pw2 || strcmp(new_pw, new_pw2) != 0) {
        neva_secure_clear(new_pw, sizeof(new_pw));
        neva_secure_clear(new_pw2, sizeof(new_pw2));
        neva_println(pw1 <= 0 ? "\npasswd: empty passwords are not allowed"
                              : "\npasswd: passwords don't match");
        return;
    }

    // Generate salt
    uint64_t random_low = neva_random();
    uint64_t random_high = neva_random();
    uint8_t salt_bytes[16];
    for (int i = 0; i < 8; i++) {
        salt_bytes[i] = (uint8_t)(random_low >> (i * 8));
        salt_bytes[i + 8] = (uint8_t)(random_high >> (i * 8));
    }
    char salt_hex[33];
    bytes_to_hex(salt_bytes, sizeof(salt_bytes), salt_hex);

    uint8_t hash[32];
    if (neva_pbkdf2_sha256((const uint8_t*)new_pw, (size_t)pw1,
                            salt_bytes, sizeof(salt_bytes),
                            PASSWORD_KDF_ITERATIONS, hash) < 0) {
        neva_println("\npasswd: password KDF failed");
        neva_secure_clear(new_pw, sizeof(new_pw));
        neva_secure_clear(new_pw2, sizeof(new_pw2));
        return;
    }
    neva_secure_clear(new_pw, sizeof(new_pw));
    neva_secure_clear(new_pw2, sizeof(new_pw2));
    char hash_hex[65];
    bytes_to_hex(hash, 32, hash_hex);
    neva_secure_clear(hash, sizeof(hash));

    // Read shadow file
    static char shadow_buf[2048];
    uint32_t sh = (uint32_t)sys_rpc(vfs_h, VFS_RPC_OPEN, (uint64_t)"/etc/shadow", 0);
    if (sh == 0) {
        neva_println("passwd: cannot open /etc/shadow");
        return;
    }
    int slen = (int)sys_rpc(sh, FILE_RPC_READ, (uint64_t)shadow_buf, sizeof(shadow_buf) - 1);
    sys_rpc(sh, FILE_RPC_CLOSE, 0, 0); // close
    if (slen <= 0) {
        neva_println("passwd: cannot read /etc/shadow");
        return;
    }
    shadow_buf[slen] = '\0';

    // Find the user's line in shadow
    int line_off = find_line_for_user(shadow_buf, slen, target_user);
    if (line_off < 0) {
        neva_println("passwd: user not found in shadow");
        return;
    }

    // Find the line boundaries
    int line_end = line_off;
    while (line_end < slen && shadow_buf[line_end] != '\n') line_end++;

    // Build new shadow line
    char new_line[256];
    int npos = 0;

    // Copy username
    int ulen = (int)strlen(target_user);
    for (int i = 0; i < ulen; i++) new_line[npos++] = target_user[i];
    new_line[npos++] = ':';

    // Write $pbkdf2-sha256$iterations$salt$hash
    const char* scheme = "$pbkdf2-sha256$10000$";
    for (int i = 0; scheme[i]; i++) new_line[npos++] = scheme[i];
    for (int i = 0; salt_hex[i]; i++) new_line[npos++] = salt_hex[i];
    new_line[npos++] = '$';
    for (int i = 0; hash_hex[i]; i++) new_line[npos++] = hash_hex[i];

    // Copy remaining fields (after the second ':') from original line
    // Original format: name:hash_field:rest...
    // Find the third ':' in the original line (after name and hash field)
    int colon_count = 0;
    int rest_start = line_off;
    for (int i = line_off; i < line_end; i++) {
        if (shadow_buf[i] == ':') {
            colon_count++;
            if (colon_count == 2) {
                rest_start = i;
                break;
            }
        }
    }
    if (colon_count >= 2) {
        for (int i = rest_start; i < line_end; i++) {
            new_line[npos++] = shadow_buf[i];
        }
    } else {
        // Append default fields
        const char* rest = ":0:0:99999:7:::";
        for (int i = 0; rest[i]; i++) new_line[npos++] = rest[i];
    }
    new_line[npos++] = '\n';
    new_line[npos] = '\0';

    // Build new shadow file content
    static char new_shadow[2048];
    int wp = 0;

    // Copy everything before the line
    for (int i = 0; i < line_off; i++) new_shadow[wp++] = shadow_buf[i];

    // Copy new line
    for (int i = 0; i < npos - 1; i++) new_shadow[wp++] = new_line[i];

    // Copy everything after the old line
    for (int i = line_end + 1; i < slen; i++) new_shadow[wp++] = shadow_buf[i];
    new_shadow[wp] = '\0';

    // Write back: create new file
    uint32_t wh = (uint32_t)sys_rpc(vfs_h, VFS_RPC_CREATE, (uint64_t)"/etc/shadow", 0);
    if (wh == 0) {
        neva_println("passwd: cannot create shadow file");
        return;
    }
    if (sys_rpc(wh, FILE_RPC_WRITE, (uint64_t)new_shadow, (uint64_t)wp)
            != (uint64_t)wp
        || sys_rpc(wh, FILE_RPC_CHMOD, 0600, 0) == (uint64_t)-1) {
        sys_rpc(wh, FILE_RPC_CLOSE, 0, 0);
        neva_println("\npasswd: failed to update shadow");
        return;
    }
    sys_rpc(wh, FILE_RPC_CLOSE, 0, 0); // close

    neva_println("\npasswd: password updated");
}
