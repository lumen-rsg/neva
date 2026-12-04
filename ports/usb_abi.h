#pragma once

#include "neva_abi.h"
#include <stddef.h>
#include <stdint.h>

#define NEVA_USB_ABI_VERSION 1U
#define NEVA_USB_REQUEST_MAGIC 0x3151554eU
#define NEVA_USB_RESULT_MAGIC 0x3152554eU
#define NEVA_USB_DATA_MAX 512U

// Device.OPEN_USB grants an exclusive, process-bound lease. QUERY is a snapshot;
// SUBMIT accepts one inline request; RETIRE asynchronously closes admission.
// No operation accepts physical addresses, ring pointers or controller slots.
typedef enum {
    USB_HOST_RPC_QUERY = 1,
    USB_HOST_RPC_SUBMIT = 2,
    USB_HOST_RPC_RETIRE = 3,
} UsbHostRpc;

typedef enum {
    NEVA_USB_OPENING = 1,
    NEVA_USB_READY,
    NEVA_USB_QUEUED,
    NEVA_USB_RUNNING,
    NEVA_USB_DONE,
    NEVA_USB_RETIRED,
    NEVA_USB_QUARANTINED,
} NevaUsbState;

typedef enum {
    NEVA_USB_NOOP = 1,
    NEVA_USB_ATTACH = 2,
    NEVA_USB_EP0_PACKET = 3,
    NEVA_USB_CONTROL = 4,
    NEVA_USB_INTERRUPT_CONFIGURE = 5,
    NEVA_USB_INTERRUPT_POLL = 6,
} NevaUsbOperation;

// INTERRUPT_CONFIGURE uses index=USB IN endpoint address, packet_size=1..64,
// value=bInterval (1..255 frames). Only direct low/full-speed interrupt endpoints.
// INTERRUPT_POLL uses length=the configured packet size. OK with actual_length=0
// means no report: one private DMA transfer may remain armed between polls.
// After configuration only POLL is admitted; RETIRE halts even an idle endpoint.
// All other request fields must be zero. These opcodes append to the V1 layout.
typedef struct {
    uint32_t magic;
    uint16_t version, size;
    uint64_t sequence;
    uint32_t operation;
    uint16_t root_port, packet_size;
    uint8_t request_type, request;
    uint16_t value, index, length;
    uint64_t reserved;
    uint8_t data[NEVA_USB_DATA_MAX];
} NevaUsbRequestV1;

// INTERRUPT_CONFIGURE uses index=USB IN endpoint address, packet_size=1..64,
// value=bInterval (1..255 frames). Only direct low/full-speed interrupt endpoints.
// INTERRUPT_POLL uses length=the configured packet size. OK with actual_length=0
// means no report: one private DMA transfer may remain armed between polls.
// After configuration only POLL is admitted; RETIRE halts even an idle endpoint.
// All other request fields must be zero. These opcodes append to the V1 layout.
typedef struct {
    uint32_t magic;
    uint16_t version, size;
    uint64_t generation, sequence;
    uint32_t state;
    int32_t status;
    uint32_t actual_length, speed;
    uint8_t data[NEVA_USB_DATA_MAX];
} NevaUsbResultV1;

_Static_assert(sizeof(NevaUsbRequestV1) == 552 && offsetof(NevaUsbRequestV1, data) == 40,
               "USB request ABI drift");
_Static_assert(sizeof(NevaUsbResultV1) == 552 && offsetof(NevaUsbResultV1, data) == 40,
               "USB result ABI drift");
