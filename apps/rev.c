//
// rev — Reverse each line of a file
//
// Usage: rev file
//

#include "libneva.h"

void main(int argc, char* argv[]) {
    if (argc < 2) {
        neva_println("rev: usage: rev file");
        sys_exit(1);
    }

    uint32_t vfs_h = neva_catalog_lookup("vfs");
    if (!vfs_h) { neva_println("rev: vfs not found"); sys_exit(1); }

    uint32_t fh = (uint32_t)sys_rpc(vfs_h, VFS_RPC_OPEN, (uint64_t)argv[1], 0);
    if (!fh) {
        neva_print("rev: cannot open ");
        neva_println(argv[1]);
        sys_exit(1);
    }

    static char line[512];
    static char buf[256];
    int line_pos = 0;
    int n;

    while ((n = (int)sys_rpc(fh, FILE_RPC_READ, (uint64_t)buf, sizeof(buf))) > 0) {
        for (int i = 0; i < n; i++) {
            if (buf[i] == '\n') {
                // Print reversed line
                for (int j = line_pos - 1; j >= 0; j--)
                    neva_putc(line[j]);
                neva_putc('\n');
                line_pos = 0;
            } else {
                if (line_pos < (int)sizeof(line) - 1)
                    line[line_pos++] = buf[i];
            }
        }
    }

    // Handle last line without trailing newline
    if (line_pos > 0) {
        for (int j = line_pos - 1; j >= 0; j--)
            neva_putc(line[j]);
        neva_putc('\n');
    }

    sys_rpc(fh, FILE_RPC_CLOSE, 0, 0);
    sys_exit(0);
}
