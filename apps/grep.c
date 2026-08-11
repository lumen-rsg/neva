//
// grep — Search for pattern in file
//
// Usage: grep pattern file
// Prints lines containing the pattern (substring match).
//

#include "libneva.h"

static int str_contains(const char* haystack, const char* needle) {
    int hlen = 0, nlen = 0;
    while (haystack[hlen]) hlen++;
    while (needle[nlen]) nlen++;
    if (nlen == 0) return 1;
    if (nlen > hlen) return 0;
    for (int i = 0; i <= hlen - nlen; i++) {
        int match = 1;
        for (int j = 0; j < nlen; j++) {
            if (haystack[i + j] != needle[j]) { match = 0; break; }
        }
        if (match) return 1;
    }
    return 0;
}

void main(int argc, char* argv[]) {
    if (argc < 3) {
        neva_println("grep: usage: grep pattern file");
        sys_exit(1);
    }

    const char* pattern = argv[1];

    uint32_t vfs_h = neva_catalog_lookup("vfs");
    if (!vfs_h) { neva_println("grep: vfs not found"); sys_exit(1); }

    uint32_t fh = (uint32_t)sys_rpc(vfs_h, VFS_RPC_OPEN, (uint64_t)argv[2], 0);
    if (!fh) {
        neva_print("grep: cannot open ");
        neva_println(argv[2]);
        sys_exit(1);
    }

    static char line[1024];
    static char buf[256];
    int line_pos = 0;
    int n;

    while ((n = (int)sys_rpc(fh, FILE_RPC_READ, (uint64_t)buf, sizeof(buf))) > 0) {
        for (int i = 0; i < n; i++) {
            if (buf[i] == '\n') {
                line[line_pos] = '\0';
                if (str_contains(line, pattern)) {
                    neva_print(line);
                    neva_putc('\n');
                }
                line_pos = 0;
            } else {
                if (line_pos < (int)sizeof(line) - 1)
                    line[line_pos++] = buf[i];
            }
        }
    }

    // Handle last line without trailing newline
    if (line_pos > 0) {
        line[line_pos] = '\0';
        if (str_contains(line, pattern)) {
            neva_print(line);
            neva_putc('\n');
        }
    }

    sys_rpc(fh, FILE_RPC_CLOSE, 0, 0);
    sys_exit(0);
}
