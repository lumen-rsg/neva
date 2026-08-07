//
// sysinfo — A simple Neva OS user application
// Demonstrates RPC syscalls from a properly-built ELF binary.
//

#include "libneva.h"

void main(void) {
    neva_println("Hello from sysinfo (ELF)!");
    sys_exit(0);
}
