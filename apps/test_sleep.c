//
// test_sleep — Verifies SYS_SLEEP blocks and wakes correctly
//

#include "libneva.h"

void main(void) {
    neva_println("SLEEP_TEST: sleeping 500ms...");
    sys_sleep(500);
    neva_println("SLEEP_TEST: PASS (woke up)");
    sys_exit(0);
}
