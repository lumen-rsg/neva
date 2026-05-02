#pragma once

#include "object.h"
#include <stdint.h>

// ============================================================================
// II2cBus Interface
// ============================================================================

typedef struct II2cBus II2cBus;

typedef struct {
    INevaObjectVTable base_vtable;

    // Perform a combined I2C transaction: write tx_len bytes then read rx_len bytes
    // Returns number of bytes read, or negative on error
    int (*xfer)(II2cBus* self, uint8_t device_addr,
                const uint8_t* tx_buf, uint8_t tx_len,
                uint8_t* rx_buf, uint8_t rx_len);

    // Scan bus for devices, writes found addresses into addr_out
    // Returns number of devices found
    int (*scan)(II2cBus* self, uint8_t* addr_out, uint8_t max_devices);
} II2cBusVTable;

struct II2cBus {
    NevaObject base;
};
