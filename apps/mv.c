//
// mv — Move / rename a file
//
// Usage: mv <src> <dest>
//

#include "libneva.h"

void main(int argc, char* argv[]) {
    if (argc < 3) {
        neva_println("Usage: mv <src> <dest>");
        sys_exit(1);
    }

    uint32_t vfs_h = neva_catalog_lookup("vfs");
    if (vfs_h == 0) {
        neva_println("mv: VFS not found");
        sys_exit(1);
    }

    int64_t ret = (int64_t)sys_rpc(vfs_h, VFS_RPC_RENAME,
                                    (uint64_t)argv[1], (uint64_t)argv[2]);
    if (ret < 0) {
        neva_print("mv: cannot rename '");
        neva_print(argv[1]);
        neva_print("' to '");
        neva_print(argv[2]);
        neva_println("'");
    }

    sys_exit(0);
}
