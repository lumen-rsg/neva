//
// ipc_buf_child — Test IPC data buffer transfer (child/sender side)
//
// Sends a buffered message to the parent, then receives a buffered reply.
//

#include "libneva.h"

void main(void) {
    // Spawn delegates a capability for sending to the parent in slot 4. No
    // PID guessing or ambient process lookup is required.
    uint32_t parent_endpoint = NEVA_PARENT_ENDPOINT;

    // Send a buffered message to parent
    char payload[] = "hello from child!";
    neva_print("[buf_child] sending buffered message to endpoint=");
    neva_print_int(parent_endpoint);
    neva_print("\n");

    uint64_t invalid = sys_ipc_call_buf(parent_endpoint, 41,
                                        (const void*)0x30000000ULL, 16, 0, 0);
    uint64_t oversized = sys_ipc_call_buf(parent_endpoint, 41, payload, 4096, 0, 0);
    if (invalid != (uint64_t)-1 || oversized != (uint64_t)-1) {
        neva_println("[buf_child] FAIL: invalid buffer accepted");
        sys_exit(0);
    }

    uint64_t result = sys_ipc_call_buf(parent_endpoint, 42,
                                        payload, 18, 0, 0);

    if (result == (uint64_t)-1) {
        neva_println("[buf_child] FAIL: ipc_call_buf returned -1");
        sys_exit(0);
    }

    neva_print("[buf_child] call returned: ");
    neva_print_int(result);
    neva_print("\n");

    if (payload[0] != 'H') {
        neva_println("[buf_child] FAIL: reply buffer was not copied back");
        sys_exit(0);
    }

    neva_println("[buf_child] PASS");
}
