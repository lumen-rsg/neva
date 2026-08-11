//
// whoami — Print current username
//

#include "libneva.h"

void main(void) {
    uint16_t uid = neva_getuid();

    // Try to look up username from /etc/passwd
    uint32_t vfs_h = neva_catalog_lookup("vfs");
    static char passwd_buf[2048];
    uint32_t ph = (uint32_t)sys_rpc(vfs_h, VFS_RPC_OPEN, (uint64_t)"/etc/passwd", 0);
    if (ph) {
        int plen = (int)sys_rpc(ph, FILE_RPC_READ, (uint64_t)passwd_buf, sizeof(passwd_buf) - 1);
        sys_rpc(ph, FILE_RPC_CLOSE, 0, 0);
        if (plen > 0) {
            passwd_buf[plen] = '\0';
            // Find uid in passwd
            int pos = 0;
            while (pos < plen) {
                int line_start = pos;
                while (pos < plen && passwd_buf[pos] != '\n') pos++;
                int line_len = pos - line_start;
                if (pos < plen) pos++;

                // Parse uid (field 2)
                int colon = 0;
                int fstart = line_start;
                uint16_t line_uid = 0;
                int name_end = 0;
                for (int i = line_start; i < line_start + line_len; i++) {
                    if (passwd_buf[i] == ':') {
                        colon++;
                        if (colon == 1) name_end = i;
                        if (colon == 2) fstart = i + 1;
                        if (colon == 3) {
                            for (int j = fstart; j < i; j++)
                                if (passwd_buf[j] >= '0' && passwd_buf[j] <= '9')
                                    line_uid = line_uid * 10 + (passwd_buf[j] - '0');
                            break;
                        }
                    }
                }
                if (line_uid == uid && name_end > line_start) {
                    // Print username
                    for (int i = line_start; i < name_end; i++)
                        neva_putc(passwd_buf[i]);
                    neva_println("");
                    return;
                }
            }
        }
    }

    // Fallback: print numeric uid
    char buf[8];
    int_to_str_buf(uid, buf, sizeof(buf));
    neva_println(buf);
}
