#pragma once

#include "object.h"
#include <stdint.h>

// ============================================================================
// GPIO Pin Direction
// ============================================================================

typedef enum {
    GPIO_DIR_INPUT  = 0,
    GPIO_DIR_OUTPUT = 1,
} GpioDirection;

// ============================================================================
// GPIO Pull Mode
// ============================================================================

typedef enum {
    GPIO_PULL_NONE = 0,
    GPIO_PULL_UP   = 1,
    GPIO_PULL_DOWN = 2,
} GpioPullMode;

// ============================================================================
// IGpio Interface
// ============================================================================

typedef struct IGpio IGpio;

typedef struct {
    INevaObjectVTable base_vtable;

    // Set pin direction (input or output)
    int (*set_dir)(IGpio* self, uint32_t pin, int direction);

    // Get pin direction, returns GpioDirection or -1
    int (*get_dir)(IGpio* self, uint32_t pin);

    // Set pin output value (0 or 1)
    int (*set_value)(IGpio* self, uint32_t pin, int value);

    // Get pin value, returns 0 or 1, or -1 on error
    int (*get_value)(IGpio* self, uint32_t pin);

    // Set pin pull mode
    int (*set_pull)(IGpio* self, uint32_t pin, int pull_mode);
} IGpioVTable;

struct IGpio {
    NevaObject base;
};
