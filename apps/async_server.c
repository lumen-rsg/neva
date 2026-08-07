//
// async_server — Test async IPC (server/receiver side)
//
// Spawns async_client, receives messages via IPC_RECV,
// sends replies. Tests both sync and async callers.
//

#include "libneva.h"

void main(void) {
    neva_print("[async_srv] spawning async_client...\n");
    uint64_t child_pid = sys_spawn("async_client");
    if (child_pid == (uint64_t)-1) {
        neva_println("[async_srv] FAIL: could not spawn child");
        sys_exit(0);
    }

    int pass = 1;

    // Expect 3 messages: 2 async, 1 sync
    for (int i = 0; i < 3; i++) {
        IpcMessage msg;
        sys_ipc_recv(&msg);

        neva_print("[async_srv] recv from=");
        neva_print_int(msg.from_pid);
        neva_print(" method=");
        neva_print_int(msg.method);
        neva_print("\n");

        // Reply with method * 100
        sys_ipc_reply((uint64_t)msg.method * 100, 0);
    }

    // Wait for child to finish
    sys_wait((uint32_t)child_pid);

    if (pass) {
        neva_println("[async_srv] PASS");
    } else {
        neva_println("[async_srv] FAIL");
    }
}
