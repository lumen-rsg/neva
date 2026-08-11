//
// id — Display user and group identity
//

#include "libneva.h"

static void find_username(const char* passwd_data, int data_len,
                          uint16_t uid, char* out, int out_max) {
    int pos = 0;
    while (pos < data_len) {
        int line_start = pos;
        while (pos < data_len && passwd_data[pos] != '\n') pos++;
        int line_len = pos - line_start;
        if (pos < data_len) pos++;

        // Parse uid from line (field 2)
        int colon = 0;
        int fstart = line_start;
        uint16_t line_uid = 0;
        char name[32];
        int name_len = 0;
        for (int i = line_start; i < line_start + line_len; i++) {
            if (passwd_data[i] == ':') {
                colon++;
                if (colon == 1) {
                    name_len = i - line_start;
                    if (name_len >= out_max) name_len = out_max - 1;
                    for (int j = 0; j < name_len; j++) name[j] = passwd_data[line_start + j];
                    name[name_len] = '\0';
                }
                if (colon == 2) fstart = i + 1;
                if (colon == 3) {
                    for (int j = fstart; j < i; j++)
                        if (passwd_data[j] >= '0' && passwd_data[j] <= '9')
                            line_uid = line_uid * 10 + (passwd_data[j] - '0');
                    break;
                }
            }
        }
        if (line_uid == uid && name_len > 0) {
            for (int i = 0; i < name_len; i++) out[i] = name[i];
            out[name_len] = '\0';
            return;
        }
    }
    // Not found, use numeric
    int_to_str_buf(uid, out, out_max);
}

void main(void) {
    uint16_t uid = neva_getuid();
    uint16_t gid = neva_getgid();
    uint16_t euid = neva_geteuid();
    uint16_t egid = neva_getegid();
    uint16_t groups[16];
    int ngroups = neva_getgroups(groups, 16);

    // Try to look up username from /etc/passwd
    char username[32];
    int_to_str_buf(uid, username, sizeof(username));

    uint32_t vfs_h = neva_catalog_lookup("vfs");
    static char passwd_buf[2048];
    uint32_t ph = (uint32_t)sys_rpc(vfs_h, VFS_RPC_OPEN, (uint64_t)"/etc/passwd", 0);
    int plen = 0;
    if (ph) {
        plen = (int)sys_rpc(ph, FILE_RPC_READ, (uint64_t)passwd_buf, sizeof(passwd_buf) - 1);
        sys_rpc(ph, FILE_RPC_CLOSE, 0, 0);
        if (plen > 0) {
            passwd_buf[plen] = '\0';
            find_username(passwd_buf, plen, uid, username, sizeof(username));
        }
    }

    neva_print("uid=");
    neva_print_int(uid);
    neva_print("(");
    neva_print(username);
    neva_print(")");

    if (euid != uid) {
        neva_print(" euid=");
        neva_print_int(euid);
    }

    neva_print(" gid=");
    neva_print_int(gid);

    if (egid != gid) {
        neva_print(" egid=");
        neva_print_int(egid);
    }

    if (ngroups > 0) {
        neva_print(" groups=");
        for (int i = 0; i < ngroups; i++) {
            if (i > 0) neva_print(",");
            neva_print_int(groups[i]);
        }
    }

    neva_println("");
}
