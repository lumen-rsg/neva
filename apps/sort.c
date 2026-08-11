//
// sort — Sort lines of a file
//
// Usage: sort file
// Reads the entire file into a static buffer, sorts lines alphabetically,
// and prints them.
//

#include "libneva.h"

#define MAX_LINES 256
#define MAX_FILE  8192

static char file_buf[MAX_FILE];
static char* lines[MAX_LINES];
static int nlines;

static int my_strcmp(const char* a, const char* b) {
    while (*a && *a == *b) { a++; b++; }
    return (unsigned char)*a - (unsigned char)*b;
}

void main(int argc, char* argv[]) {
    if (argc < 2) {
        neva_println("sort: usage: sort file");
        sys_exit(1);
    }

    uint32_t vfs_h = neva_catalog_lookup("vfs");
    if (!vfs_h) { neva_println("sort: vfs not found"); sys_exit(1); }

    uint32_t fh = (uint32_t)sys_rpc(vfs_h, VFS_RPC_OPEN, (uint64_t)argv[1], 0);
    if (!fh) {
        neva_print("sort: cannot open ");
        neva_println(argv[1]);
        sys_exit(1);
    }

    // Read entire file into buffer
    int total = 0;
    static char rbuf[256];
    int n;

    while ((n = (int)sys_rpc(fh, FILE_RPC_READ, (uint64_t)rbuf, sizeof(rbuf))) > 0) {
        for (int i = 0; i < n && total < MAX_FILE - 1; i++)
            file_buf[total++] = rbuf[i];
    }
    file_buf[total] = '\0';
    sys_rpc(fh, FILE_RPC_CLOSE, 0, 0);

    // Split into lines (null-terminate at newlines)
    nlines = 0;
    if (total > 0 && nlines < MAX_LINES) {
        lines[nlines++] = file_buf;
        for (int i = 0; i < total - 1 && nlines < MAX_LINES; i++) {
            if (file_buf[i] == '\n') {
                file_buf[i] = '\0';
                lines[nlines++] = &file_buf[i + 1];
            }
        }
    }

    // Selection sort
    for (int i = 0; i < nlines - 1; i++) {
        int min = i;
        for (int j = i + 1; j < nlines; j++) {
            if (my_strcmp(lines[j], lines[min]) < 0)
                min = j;
        }
        if (min != i) {
            char* tmp = lines[i];
            lines[i] = lines[min];
            lines[min] = tmp;
        }
    }

    // Print sorted lines
    for (int i = 0; i < nlines; i++) {
        if (lines[i][0] != '\0') {
            neva_print(lines[i]);
            neva_putc('\n');
        }
    }

    sys_exit(0);
}
