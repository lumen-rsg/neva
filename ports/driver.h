#pragma once
#include "object.h"
#include "irq.h"
#include <stdint.h>

typedef struct IDriver IDriver;

typedef struct {
    INevaObjectVTable base_vtable;
    int  (*probe)(IDriver* self);       // Return 0 if hardware found
    int  (*start)(IDriver* self);       // Init device, register IRQs
    void (*stop)(IDriver* self);        // Shutdown
    void (*handle_irq)(IDriver* self, uint32_t intid); // IRQ callback
} IDriverVTable;

struct IDriver {
    NevaObject base;
    uint32_t   intid;        // Assigned IRQ number (0 = none)
    void*      device_info;  // DTB-derived config, or NULL
};

// Driver registry
void driver_register(IDriver* drv);
void driver_probe_all(void);
