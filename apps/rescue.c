#include "libneva.h"

void main(void) {
    neva_println("B2_RESCUE_MODE: initd death recovered");
    while (1) sys_sleep(1000);
}
