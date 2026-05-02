#pragma once

#include "object.h"
#include <stdint.h>

// ============================================================================
// ISpiBus Interface
// ============================================================================

typedef struct ISpiBus ISpiBus;

typedef struct {
    INevaObjectVTable base_vtable;

    // Perform a full-duplex SPI transfer
    // Returns number of bytes transferred, or negative on error
    int (*xfer)(ISpiBus* self, uint8_t cs,
                const uint8_t* tx_buf, uint8_t tx_len,
                uint8_t* rx_buf, uint8_t rx_len);

    // Set SPI mode (0-3: clock polarity / phase)
    int (*set_mode)(ISpiBus* self, uint8_t mode);

    // Set clock speed in Hz
    int (*set_speed)(ISpiBus* self, uint32_t speed_hz);
} ISpiBusVTable;

struct ISpiBus {
    NevaObject base;
};
