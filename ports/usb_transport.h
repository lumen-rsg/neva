#pragma once

#include "neva_abi.h"
#include <stddef.h>
#include <stdint.h>

#define USB_TRANSPORT_DATA_MAX 512U

typedef struct UsbTransport UsbTransport;

typedef enum {
    USB_TRANSPORT_IDLE,
    USB_TRANSPORT_STARTING,
    USB_TRANSPORT_READY,
    USB_TRANSPORT_EXECUTING,
    USB_TRANSPORT_STOPPING,
    USB_TRANSPORT_QUARANTINED,
} UsbTransportState;

typedef enum {
    USB_TRANSPORT_NOOP = 1,
    USB_TRANSPORT_ATTACH = 2,
    USB_TRANSPORT_EP0_PACKET = 3,
    USB_TRANSPORT_CONTROL = 4,
    USB_TRANSPORT_INTERRUPT_CONFIGURE = 5,
    USB_TRANSPORT_INTERRUPT_POLL = 6,
} UsbTransportOperation;

// INTERRUPT_CONFIGURE uses index=USB IN endpoint address, packet_size=1..64,
// value=bInterval (1..255 frames). Only direct low/full-speed interrupt endpoints.
// INTERRUPT_POLL uses length=the configured packet size. OK with actual_length=0
// means no report: one private DMA transfer may remain armed between polls.
// After configuration only POLL is admitted; RETIRE halts even an idle endpoint.
// All other request fields must be zero. These opcodes append to the V1 layout.
// Internal request contract, not an EL0 ABI. Owner identities come from trusted
// callers; the EL0 capability binding supplies them, never user integers.
// No field can name DMA RAM, an xHCI slot/context/ring, MMIO or a hardware TRB.
// ATTACH uses root_port; EP0_PACKET uses packet_size; CONTROL uses the setup
// fields and an inline bounce copy. Unused fields, padding and data must be zero.
typedef struct {
    uint32_t operation;
    uint16_t root_port, packet_size;
    uint8_t request_type, request;
    uint16_t value, index, length;
    uint32_t reserved;
    uint8_t data[USB_TRANSPORT_DATA_MAX];
} UsbTransportRequest;

typedef struct {
    uint32_t actual_length, speed;
    uint8_t data[USB_TRANSPORT_DATA_MAX];
} UsbTransportResult;

typedef struct {
    uint64_t generation, completed_requests;
    UsbTransportState state;
    uint32_t cancellation_pending;
} UsbTransportInfo;

// Backends accept only validated snapshots and must copy device output into the
// result before returning. Failure may leave DMA active: the manager always
// calls stop. A failed stop quarantines the transport permanently. The backend
// must retain all DMA storage through quarantine. One backend operation at a time.
typedef struct {
    NevaStatus (*start)(void* context);
    NevaStatus (*execute)(void* context, const UsbTransportRequest*, UsbTransportResult*);
    NevaStatus (*stop)(void* context);
} UsbTransportBackend;

NevaStatus usb_transport_open(UsbTransport*, uint64_t owner, uint64_t* generation);
NevaStatus usb_transport_execute(UsbTransport*, uint64_t owner, uint64_t generation,
                                 const UsbTransportRequest*, UsbTransportResult*);
// WOULD_BLOCK revokes admission immediately; the active operation owns deferred
// stop. Observe IDLE before reuse. QUARANTINED never permits reuse or DMA free.
NevaStatus usb_transport_retire(UsbTransport*, uint64_t owner, uint64_t generation);
void usb_transport_query(UsbTransport*, UsbTransportInfo*);

// Board-owned singleton. Each build selects either the diagnostic or EL0 worker.
UsbTransport* kernel_usb_transport(void);

// Kernel mapping metadata only. Never returned through Device or USB RPCs.
typedef struct {
    uintptr_t base;
    size_t bytes;
} UsbMmioRange;
const UsbMmioRange* kernel_usb_ranges(size_t* count);
