//
// echo — Print arguments to console (tests argv passing)
//

#include "libneva.h"

void main(int argc, char* argv[]) {
    for (int i = 1; i < argc; i++) {
        if (i > 1) neva_putc(' ');
        neva_print(argv[i]);
    }
    neva_putc('\n');
    sys_exit(0);
}
