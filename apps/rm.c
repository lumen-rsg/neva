//
// rm — Delete a file
//
// Usage: rm <file>
// Supports unified paths: rm /sd/test.txt
// Bare names go to FAT32 for backward compat.
//

#include "libneva.h"

void main(int argc, char* argv[]) {
    if (argc < 2) {
        neva_println("Usage: rm <file>");
        sys_exit(1);
    }

    const char* path = argv[1];

    uint32_t vfs_h = neva_catalog_lookup("vfs");
    if (vfs_h == 0) {
        neva_println("rm: VFS not found");
        sys_exit(1);
    }

    uint64_t ret = sys_rpc(vfs_h, VFS_RPC_UNLINK, (uint64_t)path, 0);
    if (ret == (uint64_t)-1) {
        neva_print("rm: ");
        neva_print(path);
        neva_println(": not found or cannot delete");
    } else {
        neva_print("rm: deleted ");
        neva_println(path);
    }

    sys_exit(0);
}
