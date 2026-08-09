//
// async_client — Test async IPC (client/sender side)
//
// Sends 2 async calls, then 1 sync call. Collects async replies.
//

#include "libneva.h"

void main(void) {
    uint32_t my_pid = sys_getpid();
    uint32_t parent_endpoint = NEVA_PARENT_ENDPOINT;

    neva_print("[async_cli] my pid=");
    neva_print_int(my_pid);
    neva_print(" parent=");
    neva_print_int(parent_endpoint);
    neva_print("\n");

    int pass = 1;

    int64_t invalid_slot = sys_ipc_async_call_buf(
        parent_endpoint, 1, (const void*)0x30000000ULL, 16, 0, 0);
    if (invalid_slot != -1) {
        neva_println("[async_cli] FAIL: invalid buffer accepted");
        pass = 0;
    }

    // Send async call #1 (method=10, expect reply 1000)
    int64_t slot1 = sys_ipc_async_call(parent_endpoint, 10, 0, 0, 0);
    neva_print("[async_cli] async slot1=");
    neva_print_int((int)slot1);
    neva_print("\n");
    if (slot1 < 0) { pass = 0; }

    // Send async call #2 (method=20, expect reply 2000)
    int64_t slot2 = sys_ipc_async_call(parent_endpoint, 20, 0, 0, 0);
    neva_print("[async_cli] async slot2=");
    neva_print_int((int)slot2);
    neva_print("\n");
    if (slot2 < 0) { pass = 0; }

    // Send sync call (method=5, expect reply 500)
    uint64_t sync_ret = sys_ipc_call(parent_endpoint, 5, 0, 0, 0);
    neva_print("[async_cli] sync reply=");
    neva_print_int((int)sync_ret);
    neva_print("\n");
    if (sync_ret != 500) {
        neva_println("[async_cli] FAIL: sync reply wrong");
        pass = 0;
    }

    // Collect async reply #1
    if (slot1 >= 0) {
        uint64_t r1 = sys_ipc_wait((int)slot1);
        neva_print("[async_cli] async1 reply=");
        neva_print_int((int)r1);
        neva_print("\n");
        if (r1 != 1000) {
            neva_println("[async_cli] FAIL: async1 reply wrong");
            pass = 0;
        }
    }

    // Collect async reply #2
    if (slot2 >= 0) {
        uint64_t r2 = sys_ipc_wait((int)slot2);
        neva_print("[async_cli] async2 reply=");
        neva_print_int((int)r2);
        neva_print("\n");
        if (r2 != 2000) {
            neva_println("[async_cli] FAIL: async2 reply wrong");
            pass = 0;
        }
    }

    if (pass) {
        neva_println("[async_cli] PASS");
    } else {
        neva_println("[async_cli] FAIL");
    }
}
