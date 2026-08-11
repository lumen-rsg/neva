//
// touch — Create an empty file
//
// Usage: touch <file>
// If the file already exists, this is a no-op.
//

#include "libneva.h"

void main(int argc, char* argv[]) {
    if (argc < 2) {
        neva_println("Usage: touch <file>");
        sys_exit(1);
    }

    uint32_t vfs_h = neva_catalog_lookup("vfs");
    if (vfs_h == 0) {
        neva_println("touch: VFS not found");
        sys_exit(1);
    }

    // CREATE succeeds if file doesn't exist; if it exists, that's fine too
    sys_rpc(vfs_h, VFS_RPC_CREATE, (uint64_t)argv[1], 0);
    sys_exit(0);
}
