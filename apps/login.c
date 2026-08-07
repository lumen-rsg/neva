//
// login — Authenticate users and drop to their shell
//
// Runs as root (inherited from init). Reads /etc/passwd and
// /etc/shadow to verify credentials, then drops privileges
// and execs the user's shell.
//

#include "libneva.h"

#define MAX_LINE 256
#define MAX_USERS 32

typedef struct {
    char name[32];
    uint16_t uid;
    uint16_t gid;
    char home[64];
    char shell[32];
} PasswdEntry;

// Parse one line of /etc/passwd: name:x:uid:gid:gecos:home:shell
static int parse_passwd_line(const char* line, int len, PasswdEntry* entry) {
    // Find fields separated by ':'
    const char* fields[7];
    int field_idx = 0;
    const char* start = line;
    for (int i = 0; i < len && field_idx < 7; i++) {
        if (line[i] == ':') {
            fields[field_idx++] = start;
            start = line + i + 1;
            // We need null-terminated copies, but line is read-only.
            // We'll copy below.
        }
    }
    if (field_idx < 7) {
        fields[field_idx] = start;
        field_idx++;
    }
    if (field_idx < 4) return -1;

    // Copy name (field 0)
    int nlen = (int)(fields[1] - fields[0] - 1);
    if (nlen <= 0 || nlen >= (int)sizeof(entry->name)) return -1;
    for (int i = 0; i < nlen; i++) entry->name[i] = fields[0][i];
    entry->name[nlen] = '\0';

    // Parse uid (field 2)
    uint16_t uid = 0;
    const char* uid_start = fields[2];
    const char* uid_end = fields[3] - 1;
    for (const char* p = uid_start; p < uid_end; p++) {
        if (*p >= '0' && *p <= '9') uid = uid * 10 + (*p - '0');
    }
    entry->uid = uid;

    // Parse gid (field 3)
    uint16_t gid = 0;
    const char* gid_start = fields[3];
    const char* gid_end = field_idx >= 5 ? fields[4] - 1 : line + len;
    for (const char* p = gid_start; p < gid_end && *p != ':'; p++) {
        if (*p >= '0' && *p <= '9') gid = gid * 10 + (*p - '0');
    }
    entry->gid = gid;

    // Copy home (field 5) and shell (field 6) if present
    entry->home[0] = '\0';
    entry->shell[0] = '\0';
    if (field_idx >= 6) {
        int hlen = (int)(fields[6] - fields[5] - 1);
        if (hlen > 0 && hlen < (int)sizeof(entry->home)) {
            for (int i = 0; i < hlen; i++) entry->home[i] = fields[5][i];
            entry->home[hlen] = '\0';
        }
    }
    if (field_idx >= 7) {
        // shell is the rest of the line (after last ':')
        const char* shell_start = fields[6];
        int slen = len - (int)(shell_start - line);
        // Strip trailing newline
        while (slen > 0 && (shell_start[slen-1] == '\n' || shell_start[slen-1] == '\r'))
            slen--;
        // Extract just the binary name after last '/'
        const char* bin_name = shell_start;
        for (int i = 0; i < slen; i++) {
            if (shell_start[i] == '/') bin_name = shell_start + i + 1;
        }
        int blen = slen - (int)(bin_name - shell_start);
        if (blen > 0 && blen < (int)sizeof(entry->shell)) {
            for (int i = 0; i < blen; i++) entry->shell[i] = bin_name[i];
            entry->shell[blen] = '\0';
        }
    }

    return 0;
}

// Find user in passwd file content. Returns 0 on success.
static int find_user(const char* passwd_data, int data_len, const char* username,
                     PasswdEntry* result) {
    int pos = 0;
    while (pos < data_len) {
        // Find end of line
        int line_start = pos;
        while (pos < data_len && passwd_data[pos] != '\n') pos++;
        int line_len = pos - line_start;
        if (pos < data_len) pos++; // skip newline

        if (line_len <= 0) continue;

        PasswdEntry entry;
        if (parse_passwd_line(passwd_data + line_start, line_len, &entry) < 0) continue;

        if (strcmp(entry.name, username) == 0) {
            *result = entry;
            return 0;
        }
    }
    return -1;
}

// Parse shadow line: name:$salt$hash:...
// Returns 0 on success, fills salt_hex (9 bytes) and hash_hex (65 bytes).
static int parse_shadow_line(const char* line, int len, const char* username,
                             char* salt_hex, char* hash_hex) {
    // Find username field
    int pos = 0;
    // Skip to first ':'
    int name_end = 0;
    while (name_end < len && line[name_end] != ':') name_end++;

    // Check username match
    if (name_end >= (int)32 || name_end == 0) return -1;
    char line_name[32];
    for (int i = 0; i < name_end; i++) line_name[i] = line[i];
    line_name[name_end] = '\0';
    if (strcmp(line_name, username) != 0) return -1;

    // Skip ':'
    pos = name_end + 1;

    // Check for empty hash (no password)
    if (pos >= len || line[pos] == ':') {
        salt_hex[0] = '\0';
        hash_hex[0] = '\0';
        return 0;
    }

    // Parse $salt$hash format
    if (line[pos] != '$') return -1;
    pos++; // skip '$'

    // Read salt until next '$'
    int salt_start = pos;
    while (pos < len && line[pos] != '$' && line[pos] != ':') pos++;
    int salt_len = pos - salt_start;
    if (salt_len <= 0 || salt_len > 8) return -1;
    for (int i = 0; i < salt_len; i++) salt_hex[i] = line[salt_start + i];
    salt_hex[salt_len] = '\0';

    if (pos < len && line[pos] == '$') pos++; // skip '$'

    // Read hash until ':' or end
    int hash_start = pos;
    while (pos < len && line[pos] != ':') pos++;
    int hash_len = pos - hash_start;
    if (hash_len <= 0 || hash_len > 64) return -1;
    for (int i = 0; i < hash_len; i++) hash_hex[i] = line[hash_start + i];
    hash_hex[hash_len] = '\0';

    return 0;
}

// Find and parse shadow entry for a user
static int find_shadow(const char* shadow_data, int data_len, const char* username,
                       char* salt_hex, char* hash_hex) {
    int pos = 0;
    while (pos < data_len) {
        int line_start = pos;
        while (pos < data_len && shadow_data[pos] != '\n') pos++;
        int line_len = pos - line_start;
        if (pos < data_len) pos++;

        if (line_len <= 0) continue;

        if (parse_shadow_line(shadow_data + line_start, line_len, username,
                              salt_hex, hash_hex) == 0) {
            return 0;
        }
    }
    return -1;
}

static void do_login(const char* username, uint32_t vfs_h) {
    // Static buffers to avoid blowing the 4KB user stack
    static char file_buf[2048];

    // Read /etc/passwd
    uint32_t ph = (uint32_t)sys_rpc(vfs_h, VFS_RPC_OPEN, (uint64_t)"/etc/passwd", 0);
    if (ph == 0) {
        neva_println("login: cannot open /etc/passwd");
        return;
    }
    int plen = (int)sys_rpc(ph, FILE_RPC_READ, (uint64_t)file_buf, sizeof(file_buf) - 1);
    sys_rpc(ph, FILE_RPC_CLOSE, 0, 0); // close
    if (plen <= 0) {
        // Passwd empty or unreadable — fall back to root shell
        neva_println("login: /etc/passwd empty, dropping to root shell");
        sys_exec("shell", NULL, 0);
        return;
    }
    file_buf[plen] = '\0';

    // Find user
    PasswdEntry user;
    if (find_user(file_buf, plen, username, &user) < 0) {
        neva_println("login: user not found");
        return;
    }

    // Read /etc/shadow (reuse same buffer)
    uint32_t sh = (uint32_t)sys_rpc(vfs_h, VFS_RPC_OPEN, (uint64_t)"/etc/shadow", 0);
    if (sh == 0) {
        neva_println("login: cannot open /etc/shadow");
        return;
    }
    int slen = (int)sys_rpc(sh, FILE_RPC_READ, (uint64_t)file_buf, sizeof(file_buf) - 1);
    sys_rpc(sh, FILE_RPC_CLOSE, 0, 0); // close
    if (slen <= 0) {
        neva_println("login: cannot read /etc/shadow");
        return;
    }
    file_buf[slen] = '\0';

    // Find shadow entry
    char salt_hex[9];
    char hash_hex[65];
    if (find_shadow(file_buf, slen, username, salt_hex, hash_hex) < 0) {
        neva_println("login: no shadow entry");
        return;
    }

    // If hash is empty, no password required
    if (hash_hex[0] != '\0') {
        // Prompt for password
        neva_print("Password: ");
        char password[128];
        int pwlen = neva_readline_mask(password, sizeof(password), '*');

        // Compute SHA-256(salt_bytes + password)
        uint8_t salt_bytes[4];
        int salt_byte_len = hex_to_bytes(salt_hex, salt_bytes, 4);
        if (salt_byte_len < 0) {
            neva_println("login: invalid salt");
            return;
        }

        // Hash: SHA-256(salt + password)
        Sha256Ctx ctx;
        sha256_init(&ctx);
        sha256_update(&ctx, salt_bytes, (size_t)salt_byte_len);
        sha256_update(&ctx, (const uint8_t*)password, (size_t)pwlen);
        uint8_t computed[32];
        sha256_final(&ctx, computed);

        // Convert to hex
        char computed_hex[65];
        bytes_to_hex(computed, 32, computed_hex);

        // Compare
        if (strcmp(computed_hex, hash_hex) != 0) {
            neva_println("Login incorrect");
            return;
        }
    }

    // Authentication successful — drop privileges
    neva_setgid(user.gid);
    neva_setgroups(NULL, 0); // No supplementary groups for now
    neva_setuid(user.uid);

    // Exec shell (use nsh as default, or user's configured shell)
    const char* shell_name = user.shell[0] ? user.shell : "nsh";

    neva_print("login: welcome, ");
    neva_print(username);
    neva_println("");

    sys_exec(shell_name, NULL, 0);

    // If exec fails, fall through
    neva_println("login: failed to exec shell");
}

void main(void) {
    uint32_t vfs_h = sys_ns_lookup("vfs");

    while (1) {
        neva_print("neva login: ");
        char username[32];
        neva_readline(username, sizeof(username));

        if (username[0] == '\0') continue;

        do_login(username, vfs_h);
        // Small delay on failure to slow brute force
        sys_sleep(1000);
    }
}
