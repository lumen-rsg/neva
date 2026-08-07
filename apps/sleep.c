//
// sleep — Sleep for a number of seconds
//
// Usage: sleep <seconds>
//

#include "libneva.h"

void main(int argc, char* argv[]) {
    if (argc < 2) {
        neva_println("sleep: missing operand");
        sys_exit(1);
    }
    const char* arg = argv[1];
    uint64_t seconds = 0;
    for (int i = 0; arg[i]; i++) {
        if (arg[i] >= '0' && arg[i] <= '9')
            seconds = seconds * 10 + (uint64_t)(arg[i] - '0');
    }
    sys_sleep(seconds * 1000);
    sys_exit(0);
}
