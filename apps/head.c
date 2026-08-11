//
// head — Display first lines of a file
//
// Usage: head [-n N] file
//   -n N  show first N lines (default 10)
//

#include "libneva.h"

static int parse_int(const char* s) {
    int val = 0;
    for (int i = 0; s[i]; i++) {
        if (s[i] >= '0' && s[i] <= '9')
            val = val * 10 + (s[i] - '0');
        else
            break;
    }
    return val;
}

void main(int argc, char* argv[]) {
    int nlines = 10;
    int file_arg = 1;

    if (argc >= 3 && argv[1][0] == '-' && argv[1][1] == 'n') {
        nlines = parse_int(argv[2]);
        if (nlines <= 0) nlines = 10;
        file_arg = 3;
    }

    if (argc <= file_arg) {
        neva_println("head: usage: head [-n N] file");
        sys_exit(1);
    }

    uint32_t vfs_h = neva_catalog_lookup("vfs");
    if (!vfs_h) { neva_println("head: vfs not found"); sys_exit(1); }

    uint32_t fh = (uint32_t)sys_rpc(vfs_h, VFS_RPC_OPEN, (uint64_t)argv[file_arg], 0);
    if (!fh) {
        neva_print("head: cannot open ");
        neva_println(argv[file_arg]);
        sys_exit(1);
    }

    static char buf[256];
    int printed = 0;
    int n;

    while (printed < nlines &&
           (n = (int)sys_rpc(fh, FILE_RPC_READ, (uint64_t)buf, sizeof(buf))) > 0) {
        for (int i = 0; i < n && printed < nlines; i++) {
            neva_putc(buf[i]);
            if (buf[i] == '\n') printed++;
        }
    }

    sys_rpc(fh, FILE_RPC_CLOSE, 0, 0);
    sys_exit(0);
}
