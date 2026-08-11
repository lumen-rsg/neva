//
// adduser — Add a new user (root only)
//
// Usage: adduser <username>
//

#include "libneva.h"

// Find the maximum uid in passwd data (to allocate next uid)
static uint16_t find_max_uid(const char* passwd_data, int data_len) {
    uint16_t max_uid = 0;
    int pos = 0;
    while (pos < data_len) {
        int line_start = pos;
        while (pos < data_len && passwd_data[pos] != '\n') pos++;
        int line_len = pos - line_start;
        if (pos < data_len) pos++;

        // Parse uid (field 2)
        int colon = 0;
        int fstart = line_start;
        uint16_t uid = 0;
        for (int i = line_start; i < line_start + line_len; i++) {
            if (passwd_data[i] == ':') {
                colon++;
                if (colon == 2) fstart = i + 1;
                if (colon == 3) {
                    for (int j = fstart; j < i; j++)
                        if (passwd_data[j] >= '0' && passwd_data[j] <= '9')
                            uid = uid * 10 + (passwd_data[j] - '0');
                    break;
                }
            }
        }
        if (uid > max_uid) max_uid = uid;
    }
    return max_uid;
}

static int file_append(uint32_t vfs_h, const char* path, const char* data, int len) {
    // Static buffer to avoid stack overflow
    static char buf[2048];
    int existing_len = 0;
    uint32_t rh = (uint32_t)sys_rpc(vfs_h, VFS_RPC_OPEN, (uint64_t)path, 0);
    if (rh) {
        existing_len = (int)sys_rpc(rh, FILE_RPC_READ, (uint64_t)buf, sizeof(buf) - len - 2);
        sys_rpc(rh, FILE_RPC_CLOSE, 0, 0);
        if (existing_len < 0) existing_len = 0;
    }

    // Append new data
    for (int i = 0; i < len; i++) buf[existing_len + i] = data[i];
    buf[existing_len + len] = '\0';

    // Write back (create new file replaces old)
    uint32_t wh = (uint32_t)sys_rpc(vfs_h, VFS_RPC_CREATE, (uint64_t)path, 0);
    if (wh == 0) return -1;
    sys_rpc(wh, FILE_RPC_WRITE, (uint64_t)buf, (uint64_t)(existing_len + len));
    sys_rpc(wh, FILE_RPC_CLOSE, 0, 0);
    return 0;
}

void main(int argc, char* argv[]) {
    (void)argc;
    if (neva_getuid() != 0) {
        neva_println("adduser: only root can add users");
        return;
    }

    char username_buf[32];
    const char* username = NULL;
    // argv from shell: argv_buf = "adduser bob" -> argv[0]="adduser", argv[1]="bob"
    if (argc > 1 && argv && argv[1] && argv[1][0] != '\0') {
        username = argv[1];
    }
    if (!username || username[0] == '\0') {
        neva_print("Username: ");
        neva_readline(username_buf, sizeof(username_buf));
        username = username_buf;
        if (username[0] == '\0') return;
    }

    uint32_t vfs_h = neva_catalog_lookup("vfs");

    // Read current passwd
    static char passwd_buf[2048];
    uint32_t ph = (uint32_t)sys_rpc(vfs_h, VFS_RPC_OPEN, (uint64_t)"/etc/passwd", 0);
    if (!ph) { neva_println("adduser: cannot open /etc/passwd"); return; }
    int plen = (int)sys_rpc(ph, FILE_RPC_READ, (uint64_t)passwd_buf, sizeof(passwd_buf) - 1);
    sys_rpc(ph, FILE_RPC_CLOSE, 0, 0);
    if (plen < 0) plen = 0;
    passwd_buf[plen] = '\0';

    // Allocate uid: next available >= 1000
    uint16_t new_uid = find_max_uid(passwd_buf, plen);
    if (new_uid < 1000) new_uid = 1000;
    else new_uid++;

    // Build passwd line: username:x:uid:gid:username:/home/username:/bin/nsh
    char line[256];
    int lp = 0;
    for (int i = 0; username[i] && lp < 200; i++) line[lp++] = username[i];

    const char* rest = ":x:";
    for (int i = 0; rest[i]; i++) line[lp++] = rest[i];

    char uid_str[8];
    int_to_str_buf(new_uid, uid_str, sizeof(uid_str));
    for (int i = 0; uid_str[i]; i++) line[lp++] = uid_str[i];

    line[lp++] = ':';
    for (int i = 0; uid_str[i]; i++) line[lp++] = uid_str[i]; // gid = uid

    line[lp++] = ':';
    for (int i = 0; username[i]; i++) line[lp++] = username[i]; // gecos = username

    const char* rest2 = ":/home/";
    for (int i = 0; rest2[i]; i++) line[lp++] = rest2[i];
    for (int i = 0; username[i]; i++) line[lp++] = username[i];

    const char* rest3 = ":/bin/nsh\n";
    for (int i = 0; rest3[i]; i++) line[lp++] = rest3[i];
    line[lp] = '\0';

    // Append to passwd
    if (file_append(vfs_h, "/etc/passwd", line, lp) < 0) {
        neva_println("adduser: failed to update passwd");
        return;
    }

    // New accounts are locked until an administrator sets a password.
    int slp = 0;
    char sline[128];
    for (int i = 0; username[i]; i++) sline[slp++] = username[i];
    const char* shadow_rest = ":!:0:0:99999:7:::\n";
    for (int i = 0; shadow_rest[i]; i++) sline[slp++] = shadow_rest[i];
    sline[slp] = '\0';
    if (file_append(vfs_h, "/etc/shadow", sline, slp) == 0) {
        uint32_t shadow = (uint32_t)sys_rpc(
            vfs_h, VFS_RPC_OPEN, (uint64_t)"/etc/shadow", 0);
        if (shadow != 0) {
            sys_rpc(shadow, FILE_RPC_CHMOD, 0600, 0);
            sys_rpc(shadow, FILE_RPC_CLOSE, 0, 0);
        }
    }

    // Append to group
    int glp = 0;
    char gline[128];
    for (int i = 0; username[i]; i++) gline[glp++] = username[i];
    gline[glp++] = ':';
    gline[glp++] = 'x';
    gline[glp++] = ':';
    for (int i = 0; uid_str[i]; i++) gline[glp++] = uid_str[i];
    gline[glp++] = ':';
    gline[glp++] = '\n';
    gline[glp] = '\0';
    file_append(vfs_h, "/etc/group", gline, glp);

    // Create home directory
    char home_path[128] = "/home/";
    int hplen = (int)strlen(home_path);
    for (int i = 0; username[i] && hplen < 126; i++) home_path[hplen++] = username[i];
    home_path[hplen] = '\0';
    sys_rpc(vfs_h, VFS_RPC_MKDIR, (uint64_t)home_path, 0);

    neva_print("adduser: user '");
    neva_print(username);
    neva_print("' added with uid=");
    neva_print_int(new_uid);
    neva_println("");
}
