//
// Verify explicit close, slot reuse, and stale-generation rejection at EL0.
//

#include "libneva.h"

void main(void) {
    uint32_t vfs = sys_ns_lookup("vfs");
    uint32_t previous = 0;

    if (vfs == 0) {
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

    neva_println("HANDLE_CLOSE_TEST: PASS");
    sys_exit(0);
}
