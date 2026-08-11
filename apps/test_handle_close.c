//
// Verify explicit close, slot reuse, and stale-generation rejection at EL0.
//

#include "libneva.h"

void main(void) {
    uint32_t vfs = neva_catalog_lookup("vfs");
    uint32_t previous = 0;
    uint64_t before[4] = { 0, 0, 0, 0 };
    uint64_t after[4] = { 0, 0, 0, 0 };

    if (vfs == 0
        || sys_rpc(3, SYSTEM_RPC_MEM_INFO, (uint64_t)(uintptr_t)before,
                   sizeof(before)) != 4) {
        neva_println("HANDLE_CLOSE_TEST: FAIL vfs lookup");
        sys_exit(1);
    }

    for (int iteration = 0; iteration < 64; iteration++) {
        uint32_t file = (uint32_t)sys_rpc(
            vfs, VFS_RPC_OPEN, (uint64_t)(uintptr_t)"/etc/passwd", 0);
        if (file == 0 || file == (uint32_t)-1
            || (previous != 0
                && sys_rpc(previous, FILE_RPC_SIZE, 0, 0) != (uint64_t)-1)
            || sys_rpc(file, FILE_RPC_CLOSE, 0, 0) == (uint64_t)-1
            || sys_handle_close(file) != 0
            || sys_rpc(file, FILE_RPC_SIZE, 0, 0) != (uint64_t)-1
            || sys_handle_close(file) != -1) {
            neva_println("HANDLE_CLOSE_TEST: FAIL lifecycle");
            sys_exit(1);
        }
        previous = file;
    }

    if (sys_rpc(3, SYSTEM_RPC_MEM_INFO, (uint64_t)(uintptr_t)after,
                sizeof(after)) != 4
        || after[0] != before[0]) {
        neva_println("HANDLE_CLOSE_TEST: FAIL object leak");
        sys_exit(1);
    }

    neva_println("HANDLE_CLOSE_TEST: PASS");
    sys_exit(0);
}
