//
// kmsg — Display kernel message buffer with timestamps
//
// User-space app that reads from the kmsg kernel object and prints to console.
//

#include "libneva.h"

void main(void) {
    // Look up the bounded kmsg catalog entry.
    uint32_t kmsg_h = neva_catalog_lookup("kmsg");
    if (kmsg_h == 0) {
        neva_println("kmsg: device not found");
        return;
    }

    // Read the buffer in chunks
    char buf[256];
    int total = 0;

    for (;;) {
        int n = (int)sys_rpc(kmsg_h, FILE_RPC_READ, (uint64_t)buf, sizeof(buf) - 1);
        if (n <= 0) break;
        buf[n] = '\0';
        neva_print(buf);
        total += n;
    }

    if (total == 0) {
        neva_println("kmsg: buffer is empty");
    }
}
