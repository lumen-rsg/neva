//
// wc — Word, line, and byte count
//
// Usage: wc [-lwc] file
//   -l  line count
//   -w  word count
//   -c  byte count
// Default: show all counts
//

#include "libneva.h"

void main(int argc, char* argv[]) {
    int show_lines = 0, show_words = 0, show_bytes = 0;
    int file_arg = 1;

    if (argc >= 2 && argv[1][0] == '-') {
        file_arg = 2;
        for (int i = 1; argv[1][i]; i++) {
            if (argv[1][i] == 'l') show_lines = 1;
            else if (argv[1][i] == 'w') show_words = 1;
            else if (argv[1][i] == 'c') show_bytes = 1;
        }
    }
    // Default: show all
    if (!show_lines && !show_words && !show_bytes)
        show_lines = show_words = show_bytes = 1;

    if (argc <= file_arg) {
        neva_println("wc: usage: wc [-lwc] file");
        sys_exit(1);
    }

    uint32_t vfs_h = neva_catalog_lookup("vfs");
    if (!vfs_h) { neva_println("wc: vfs not found"); sys_exit(1); }

    uint32_t fh = (uint32_t)sys_rpc(vfs_h, VFS_RPC_OPEN, (uint64_t)argv[file_arg], 0);
    if (!fh) {
        neva_print("wc: cannot open ");
        neva_println(argv[file_arg]);
        sys_exit(1);
    }

    int lines = 0, words = 0, bytes = 0;
    int in_word = 0;
    static char buf[256];
    int n;

    while ((n = (int)sys_rpc(fh, FILE_RPC_READ, (uint64_t)buf, sizeof(buf))) > 0) {
        bytes += n;
        for (int i = 0; i < n; i++) {
            if (buf[i] == '\n') lines++;
            if (buf[i] == ' ' || buf[i] == '\t' ||
                buf[i] == '\n' || buf[i] == '\r') {
                in_word = 0;
            } else {
                if (!in_word) words++;
                in_word = 1;
            }
        }
    }

    sys_rpc(fh, FILE_RPC_CLOSE, 0, 0);

    if (show_lines) { neva_print("  "); neva_print_int(lines); }
    if (show_words) { neva_print("  "); neva_print_int(words); }
    if (show_bytes) { neva_print("  "); neva_print_int(bytes); }
    neva_print(" ");
    neva_println(argv[file_arg]);

    sys_exit(0);
}
