//
// ipc_child — IPC client for rendezvous test
//
// Takes parent PID via argv[1], sends IPC_CALL, verifies reply == 0x42.
//

#include "libneva.h"

static uint32_t parse_uint(const char* s) {
    uint32_t v = 0;
    while (*s >= '0' && *s <= '9') {
        v = v * 10 + (uint32_t)(*s - '0');
        s++;
    }
    return v;
}

void main(int argc, char* argv[]) {
    uint32_t parent_endpoint = argc >= 2
        ? parse_uint(argv[1]) : NEVA_PARENT_ENDPOINT;

    neva_print("IPC_CHILD: calling parent pid=");
    neva_print_int(parent_endpoint);
    neva_println("");

    uint64_t reply = sys_ipc_call(parent_endpoint, 99, 1234, 0, 0);

    neva_print("IPC_CHILD: reply=");
    neva_print_int(reply);
    neva_println("");

    if (reply == 0x42) {
        neva_println("IPC_CHILD: PASS");
    } else {
        neva_println("IPC_CHILD: FAIL (expected 0x42)");
        sys_exit(1);
    }

    sys_exit(0);
}
