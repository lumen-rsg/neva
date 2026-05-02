#include "driver.h"
#include "debug.h"

#define MAX_DRIVERS 8

static IDriver* driver_registry[MAX_DRIVERS];
static int driver_count = 0;

void driver_register(IDriver* drv) {
    if (!drv || driver_count >= MAX_DRIVERS) return;
    driver_registry[driver_count++] = drv;
}

void driver_probe_all(void) {
    for (int i = 0; i < driver_count; i++) {
        IDriver* drv = driver_registry[i];
        const IDriverVTable* vt = (const IDriverVTable*)drv->base.vtable;

        if (vt->probe && vt->probe(drv) == 0) {
            if (vt->start) {
                vt->start(drv);
            }
        }
    }
}
