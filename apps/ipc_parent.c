//
// ipc_parent — IPC server for rendezvous test
//
// Blocks on sys_ipc_recv(), prints received message,
// replies with 0x42, prints PASS.
//

#include "libneva.h"

void main(void) {
    uint64_t child_pid = sys_spawn("ipc_child");
    if (child_pid == (uint64_t)-1) {
        neva_println("IPC_PARENT: FAIL (spawn)");
        sys_exit(1);
    }
    neva_println("IPC_PARENT: waiting for message...");

    IpcMessage msg;
    uint32_t from = sys_ipc_recv(&msg);

    neva_print("IPC_PARENT: from=");
    neva_print_int(from);
    neva_print(" method=");
    neva_print_int(msg.method);
    neva_print(" arg0=");
    neva_print_int(msg.arg0);
    neva_println("");

    sys_ipc_reply(0x42, 0);

    if (sys_wait((uint32_t)child_pid) != 0) {
        neva_println("IPC_PARENT: FAIL (child status)");
        sys_exit(1);
    }

    neva_println("IPC_PARENT: PASS");
    sys_exit(0);
}
