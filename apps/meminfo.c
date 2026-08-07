//
// meminfo — Display memory statistics
//

#include "libneva.h"

void main(void) {
    uint64_t info[4];
    sys_rpc(3, SYSTEM_RPC_MEM_INFO, (uint64_t)info, sizeof(info));

    neva_print("Heap: ");
    neva_print_int(info[0]);
    neva_print(" / ");
    neva_print_int(info[1]);
    neva_println(" bytes");

    neva_print("Pages: ");
    neva_print_int(info[2]);
    neva_print(" free / ");
    neva_print_int(info[3]);
    neva_println(" total");

    sys_exit(0);
}
