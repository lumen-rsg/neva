//
// cp — Copy a file to a new destination
//
// Usage: cp <src> <dest>
// Supports unified paths: cp /ram/hello.txt /sd/test.txt
// Bare names search all mounts; destinations with / go to unified VFS.
//

#include "libneva.h"

void main(int argc, char* argv[]) {
    if (argc < 3) {
        neva_println("Usage: cp <src> <dest>");
        sys_exit(1);
    }

    const char* src = argv[1];
    const char* dest = argv[2];

    uint32_t vfs_h = neva_catalog_lookup("vfs");
    if (vfs_h == 0) {
        neva_println("cp: VFS not found");
        sys_exit(0);
    }

    // Open source file via unified VFS
    uint32_t src_h = (uint32_t)sys_rpc(vfs_h, VFS_RPC_OPEN, (uint64_t)src, 0);
    if (src_h == 0) {
        neva_print("cp: ");
        neva_print(src);
        neva_println(": not found");
        sys_exit(0);
    }

    // Get source file size
    uint64_t src_size = sys_rpc(src_h, FILE_RPC_SIZE, 0, 0);

    // Create destination file via unified VFS
    uint32_t dst_h = (uint32_t)sys_rpc(vfs_h, VFS_RPC_CREATE, (uint64_t)dest, 0);
    if (dst_h == 0 || dst_h == (uint32_t)(uint64_t)-1) {
        neva_println("cp: cannot create destination");
        sys_exit(0);
    }

    // Copy in 128-byte chunks
    uint64_t total = 0;
    while (total < src_size) {
        char buf[128];
        for (int i = 0; i < 128; i++) buf[i] = 0;

        uint64_t remaining = src_size - total;
        uint32_t to_read = (remaining < 128) ? (uint32_t)remaining : 128;

        int n = (int)sys_rpc(src_h, FILE_RPC_READ, (uint64_t)buf, to_read);
        if (n <= 0) break;

        int w = (int)sys_rpc(dst_h, FILE_RPC_WRITE, (uint64_t)buf, (uint64_t)n);
        if (w < 0) {
            neva_println("cp: write error");
            break;
        }

        total += (uint64_t)n;
    }

    neva_print("cp: ");
    neva_print_int(total);
    neva_print(" bytes copied to ");
    neva_println(dest);

    sys_exit(0);
}
