//
// ps — List running processes
//

#include "libneva.h"

void main(void) {
    // Each entry: pid(4) + state(4) + parent(4) + pad(4) = 16 bytes
    uint8_t buf[256];
    int n = (int)sys_rpc(3, 3, (uint64_t)buf, sizeof(buf));

    neva_print("PID  STATE  PARENT\n");
    for (int i = 0; i < n; i++) {
        uint32_t* e = (uint32_t*)(buf + i * 16);
        neva_print_int(e[0]);
        neva_print("    ");
        // State: 0=READY, 1=RUNNING, 2=BLOCKED, 3=DEAD
        const char* state_str;
        switch (e[1]) {
        case 0: state_str = "READY  "; break;
        case 1: state_str = "RUNNING"; break;
        case 2: state_str = "BLOCKED"; break;
        case 3: state_str = "DEAD   "; break;
        default: state_str = "UNK    "; break;
        }
        neva_print(state_str);
        neva_print(" ");
        neva_print_int(e[2]);
        neva_print("\n");
    }
    sys_exit();
}
