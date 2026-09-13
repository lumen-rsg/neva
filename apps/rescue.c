#include "libneva.h"

// Initd's graph is gone. This sealed nsh mode needs only the bootstrap console;
// it must not wait for ttyd, a namespace provider, or the session manager.
void main(void) {
    neva_println("B2_RESCUE_MODE: initd death recovered");
    neva_println("nsh: sealed recovery mode (console only)");
    char line[128];
    for (;;) {
        neva_print("nsh[rescue]> ");
        if (neva_readline(line, sizeof(line)) <= 0) continue;
        if (strcmp(line, "help") == 0) {
            neva_println("Commands: help, about, status, echo <text>");
        } else if (strcmp(line, "about") == 0) {
            neva_println("nsh: Neva recovery shell; service graph unavailable");
        } else if (strcmp(line, "status") == 0) {
            neva_println("NSH_RESCUE_STATUS: console available; initd unavailable");
        } else if (strncmp(line, "echo ", 5) == 0) {
            neva_println(line + 5);
        } else {
            neva_println("nsh: command unavailable in sealed recovery mode");
        }
    }
}
