//
// ln — Create a hard link
//
// Usage: ln <existing> <new_path>
//

#include "libneva.h"

void main(int argc, char* argv[]) {
    if (argc < 3) {
        neva_println("Usage: ln <existing> <new_path>");
        sys_exit(1);
    }

    uint32_t vfs_h = neva_catalog_lookup("vfs");
    if (vfs_h == 0) {
        neva_println("ln: VFS not found");
        sys_exit(1);
    }

    int64_t ret = (int64_t)sys_rpc(vfs_h, VFS_RPC_LINK,
                                    (uint64_t)argv[1], (uint64_t)argv[2]);
    if (ret < 0) {
        neva_print("ln: cannot link '");
        neva_print(argv[1]);
        neva_print("' to '");
        neva_print(argv[2]);
        neva_println("'");
    }

    sys_exit(0);
}
