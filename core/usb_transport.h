#pragma once
#include "../ports/usb_transport.h"
#include "spinlock.h"

// Private manager state, initialized once before publishing to concurrent clients.
struct UsbTransport {
    SpinLock lock;
    const UsbTransportBackend* backend;
    void* context;
    uint64_t owner, generation, completed_requests;
    UsbTransportState state;
    uint32_t cancel, attached, interrupt_packet, speed;
};

void usb_transport_init(UsbTransport*, const UsbTransportBackend*, void* context);
