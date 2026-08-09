//
// ipc_buf_parent — Test IPC data buffer transfer (parent/receiver side)
//
// Spawns ipc_buf_child, receives a buffered message, verifies content,
// then sends a buffered reply.
//

#include "libneva.h"

void main(void) {
    neva_print("[buf_parent] spawning ipc_buf_child...\n");
    uint64_t child_pid = sys_spawn("ipc_buf_child");
    if (child_pid == (uint64_t)-1) {
        neva_println("[buf_parent] FAIL: could not spawn child");
        sys_exit(0);
    }

    // Wait for child's buffered message
    IpcMessage msg;
    sys_ipc_recv(&msg);

    neva_print("[buf_parent] received from pid=");
    neva_print_int(msg.from_pid);
    neva_print(" method=");
    neva_print_int(msg.method);
    neva_print(" buf_len=");
    neva_print_int(msg.buf_len);
    neva_print("\n");

    int pass = 1;

    // Test 1: Check method and buffer length
    if (msg.method != 42 || msg.buf_len == 0) {
        neva_println("[buf_parent] FAIL: bad method or no buffer");
        pass = 0;
    }

    // Test 2: Read buffer data from the fixed mapping
    if (msg.buf_len > 0 && pass) {
        char* buf = (char*)USER_IPCBUF_BASE;
        // Verify the expected string
        const char* expected = "hello from child!";
        int match = 1;
        for (int i = 0; i < 17; i++) {
            if (buf[i] != expected[i]) { match = 0; break; }
        }
        if (match && buf[17] == '\0') {
            neva_print("[buf_parent] buffer content: ");
            neva_print(buf);
            neva_print("\n");
        } else {
            neva_println("[buf_parent] FAIL: buffer content mismatch");
            pass = 0;
        }
        buf[0] = 'H';
    }

    // Test 3: Reply to child (unblocks it)
    sys_ipc_reply(0, 0);

    // A completed receive window is immediately unmapped. Attempting to use
    // its old address as an RPC string must fail instead of observing a freed
    // or subsequently reused IPC frame.
    if (sys_rpc(1, CONSOLE_RPC_PRINT, USER_IPCBUF_BASE, 0) != (uint64_t)-1) {
        neva_println("[buf_parent] FAIL: stale receive window retained");
        pass = 0;
    }

    // Wait for child to exit
    sys_wait((uint32_t)child_pid);

    if (pass) {
        neva_println("[buf_parent] PASS");
    } else {
        neva_println("[buf_parent] FAIL");
    }
}
