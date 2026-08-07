//
// yes — Repeatedly output a string
//
// Usage: yes [string]
// Default: output "y" repeatedly. Runs until killed.
//

#include "libneva.h"

void main(int argc, char* argv[]) {
    const char* msg = "y";
    if (argc > 1) msg = argv[1];

    for (;;)
        neva_println(msg);
}
