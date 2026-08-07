//
// su — Switch user
//
// Usage: su [username]
// Defaults to root. Prompts for target user's password if not already root.
//

#include "libneva.h"

static int find_user_uid_gid(const char* passwd_data, int data_len,
                              const char* username, uint16_t* out_uid, uint16_t* out_gid) {
    int pos = 0;
    int ulen = (int)strlen(username);
    while (pos < data_len) {
        int line_start = pos;
        while (pos < data_len && passwd_data[pos] != '\n') pos++;
        int line_len = pos - line_start;
        if (pos < data_len) pos++;

        // Check username match at start of line
        if (line_len > ulen + 1) {
            int match = 1;
            for (int i = 0; i < ulen; i++) {
                if (passwd_data[line_start + i] != username[i]) { match = 0; break; }
            }
            if (match && passwd_data[line_start + ulen] == ':') {
                // Parse uid and gid (fields 2 and 3)
                int colon = 0;
                int fstart = line_start;
                uint16_t uid = 0, gid = 0;
                for (int i = line_start; i < line_start + line_len; i++) {
                    if (passwd_data[i] == ':') {
                        colon++;
                        if (colon == 2) fstart = i + 1; // start of uid field
                        if (colon == 3) {
                            // Parse uid from fstart to i
                            for (int j = fstart; j < i; j++)
                                if (passwd_data[j] >= '0' && passwd_data[j] <= '9')
                                    uid = uid * 10 + (passwd_data[j] - '0');
                            fstart = i + 1; // start of gid field
                        }
                        if (colon == 4) {
                            for (int j = fstart; j < i; j++)
                                if (passwd_data[j] >= '0' && passwd_data[j] <= '9')
                                    gid = gid * 10 + (passwd_data[j] - '0');
                            break;
                        }
                    }
                }
                *out_uid = uid;
                *out_gid = gid;
                return 0;
            }
        }
    }
    return -1;
}

// Verify password for a user from shadow file
static int verify_password(const char* shadow_data, int data_len,
                            const char* username, const char* password) {
    int pos = 0;
    int ulen = (int)strlen(username);
    while (pos < data_len) {
        int line_start = pos;
        while (pos < data_len && shadow_data[pos] != '\n') pos++;
        int line_len = pos - line_start;
        if (pos < data_len) pos++;

        // Check username
        if (line_len <= ulen + 1) continue;
        int match = 1;
        for (int i = 0; i < ulen; i++) {
            if (shadow_data[line_start + i] != username[i]) { match = 0; break; }
        }
        if (!match || shadow_data[line_start + ulen] != ':') continue;

        // Found user. Parse $salt$hash
        int fpos = line_start + ulen + 1; // skip "username:"
        if (fpos >= line_start + line_len || shadow_data[fpos] == ':') {
            // Empty hash = no password
            return 0;
        }
        if (shadow_data[fpos] != '$') return -1;
        fpos++;

        // Read salt
        int salt_start = fpos;
        while (fpos < line_start + line_len && shadow_data[fpos] != '$' && shadow_data[fpos] != ':')
            fpos++;
        int salt_len = fpos - salt_start;

        if (fpos < line_start + line_len && shadow_data[fpos] == '$') fpos++;

        // Read hash
        int hash_start = fpos;
        while (fpos < line_start + line_len && shadow_data[fpos] != ':') fpos++;
        int hash_len = fpos - hash_start;

        if (hash_len == 0) return 0; // No password set

        // Compute hash
        char salt_hex[9];
        for (int i = 0; i < salt_len && i < 8; i++) salt_hex[i] = shadow_data[salt_start + i];
        salt_hex[salt_len] = '\0';

        uint8_t salt_bytes[4];
        int sbl = hex_to_bytes(salt_hex, salt_bytes, 4);
        if (sbl < 0) return -1;

        Sha256Ctx ctx;
        sha256_init(&ctx);
        sha256_update(&ctx, salt_bytes, (size_t)sbl);
        sha256_update(&ctx, (const uint8_t*)password, (size_t)strlen(password));
        uint8_t computed[32];
        sha256_final(&ctx, computed);

        char computed_hex[65];
        bytes_to_hex(computed, 32, computed_hex);

        // Compare
        char stored_hex[65];
        for (int i = 0; i < hash_len && i < 64; i++) stored_hex[i] = shadow_data[hash_start + i];
        stored_hex[hash_len] = '\0';

        return (strcmp(computed_hex, stored_hex) == 0) ? 0 : -1;
    }
    return -1;
}

void main(int argc, char* argv[]) {
    (void)argc;
    const char* target_user = "root";
    if (argv && argv[1]) target_user = argv[1];

    uint32_t vfs_h = sys_ns_lookup("vfs");
    uint16_t my_uid = neva_getuid();

    // Read /etc/passwd
    static char passwd_buf[2048];
    uint32_t ph = (uint32_t)sys_rpc(vfs_h, VFS_RPC_OPEN, (uint64_t)"/etc/passwd", 0);
    if (ph == 0) { neva_println("su: cannot open /etc/passwd"); return; }
    int plen = (int)sys_rpc(ph, FILE_RPC_READ, (uint64_t)passwd_buf, sizeof(passwd_buf) - 1);
    sys_rpc(ph, FILE_RPC_CLOSE, 0, 0);
    if (plen <= 0) { neva_println("su: cannot read /etc/passwd"); return; }
    passwd_buf[plen] = '\0';

    // Find target user
    uint16_t target_uid, target_gid;
    if (find_user_uid_gid(passwd_buf, plen, target_user, &target_uid, &target_gid) < 0) {
        neva_print("su: user '");
        neva_print(target_user);
        neva_println("' not found");
        return;
    }

    // If not root, prompt for target user's password
    if (my_uid != 0) {
        neva_print("Password: ");
        char password[128];
        neva_readline_mask(password, sizeof(password), '*');

        // Read shadow and verify
        static char shadow_buf[2048];
        uint32_t sh = (uint32_t)sys_rpc(vfs_h, VFS_RPC_OPEN, (uint64_t)"/etc/shadow", 0);
        if (sh == 0) { neva_println("\nsu: cannot open /etc/shadow"); return; }
        int slen = (int)sys_rpc(sh, FILE_RPC_READ, (uint64_t)shadow_buf, sizeof(shadow_buf) - 1);
        sys_rpc(sh, FILE_RPC_CLOSE, 0, 0);
        if (slen <= 0) { neva_println("\nsu: cannot read /etc/shadow"); return; }
        shadow_buf[slen] = '\0';

        if (verify_password(shadow_buf, slen, target_user, password) < 0) {
            neva_println("\nsu: authentication failed");
            return;
        }
        neva_println("");
    }

    // Drop privileges and exec shell
    neva_setgid(target_gid);
    neva_setgroups(NULL, 0);
    neva_setuid(target_uid);

    sys_exec("nsh", NULL, 0);

    neva_println("su: failed to exec shell");
}
