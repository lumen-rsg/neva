//
// Verify that a delegated console handle cannot regain RPC authority.
//

#include "libneva.h"

void main(void) {
    uint64_t result = sys_rpc(1, CONSOLE_RPC_PUTC, 'X', 0);
    sys_exit(result == (uint64_t)-1 ? 0 : 1);
}
