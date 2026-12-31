#include "usb_transport.h"

void usb_transport_init(UsbTransport* transport, const UsbTransportBackend* backend, void* context) {
    *transport = (UsbTransport){.backend = backend, .context = context};
    spinlock_init(&transport->lock);
}

static void unlock(UsbTransport* t, uint64_t flags) {
    spinlock_release(&t->lock);
    spinlock_irq_restore(flags);
}

static NevaStatus identity(UsbTransport* t, uint64_t owner, uint64_t generation) {
    if (!generation || generation != t->generation || t->state == USB_TRANSPORT_IDLE)
        return NEVA_STATUS_STALE;
    if (!owner || owner != t->owner) return NEVA_STATUS_ACCESS_DENIED;
    if (t->state == USB_TRANSPORT_QUARANTINED) return NEVA_STATUS_IO;
    return NEVA_STATUS_OK;
}

// Called only by the thread that moved the state to STOPPING. No lock is held
// while hardware polls; cancellation/revocation must never wait behind MMIO.
static NevaStatus finish_stop(UsbTransport* t) {
    NevaStatus status = t->backend->stop(t->context);
    uint64_t flags = spinlock_acquire_irqsave(&t->lock);
    t->attached = t->interrupt_packet = t->speed = 0;
    t->cancel = 0;
    if (status == NEVA_STATUS_OK) {
        t->state = USB_TRANSPORT_IDLE;
        t->owner = 0;
    } else t->state = USB_TRANSPORT_QUARANTINED;
    unlock(t, flags);
    return status == NEVA_STATUS_OK ? NEVA_STATUS_OK : NEVA_STATUS_IO;
}

NevaStatus usb_transport_open(UsbTransport* t, uint64_t owner, uint64_t* generation) {
    if (!t || !owner || !generation || !t->backend || !t->backend->start
        || !t->backend->execute || !t->backend->stop) return NEVA_STATUS_INVALID_ARGUMENT;
    uint64_t flags = spinlock_acquire_irqsave(&t->lock);
    if (t->state != USB_TRANSPORT_IDLE || t->generation == UINT64_MAX) {
        NevaStatus status = t->state == USB_TRANSPORT_QUARANTINED ? NEVA_STATUS_IO
            : t->generation == UINT64_MAX ? NEVA_STATUS_LIMIT_REACHED : NEVA_STATUS_BUSY;
        unlock(t, flags);
        return status;
    }
    t->state = USB_TRANSPORT_STARTING;
    t->owner = owner;
    uint64_t current = ++t->generation;
    unlock(t, flags);
    NevaStatus status = t->backend->start(t->context);
    flags = spinlock_acquire_irqsave(&t->lock);
    if (status != NEVA_STATUS_OK || t->cancel) {
        if (t->cancel) status = NEVA_STATUS_CANCELLED;
        t->state = USB_TRANSPORT_STOPPING;
        unlock(t, flags);
        return finish_stop(t) == NEVA_STATUS_OK ? status : NEVA_STATUS_IO;
    }
    t->state = USB_TRANSPORT_READY;
    *generation = current;
    unlock(t, flags);
    return NEVA_STATUS_OK;
}

static int bytes_all_zero(const uint8_t* data, size_t offset, size_t total) {
    size_t i = offset;
    while (i < total && (i & 7U) != 0U) {
        if (data[i++] != 0U) return 0;
    }
    uint64_t acc = 0ULL;
    for (; i + sizeof(uint64_t) <= total; i += sizeof(uint64_t)) {
        uint64_t word = 0ULL;
        __builtin_memcpy(&word, data + i, sizeof(word));
        acc |= word;
    }
    if (acc != 0ULL) return 0;
    while (i < total) {
        if (data[i++] != 0U) return 0;
    }
    return 1;
}

static int request_valid(const UsbTransportRequest* r) {
    if (r->reserved || r->length > USB_TRANSPORT_DATA_MAX) return 0;
    if (r->operation == USB_TRANSPORT_INTERRUPT_CONFIGURE || r->operation == USB_TRANSPORT_INTERRUPT_POLL) {
        if (r->root_port || r->request_type || r->request) return 0;
        if (!bytes_all_zero(r->data, 0U, sizeof(r->data))) return 0;
        if (r->operation == USB_TRANSPORT_INTERRUPT_CONFIGURE)
            return r->index >= 0x81 && r->index <= 0x8f && r->packet_size >= 1
                && r->packet_size <= 64 && r->value >= 1 && r->value <= 255 && !r->length;
        return !r->index && !r->packet_size && !r->value && r->length >= 1 && r->length <= 64;
    }
    if (r->operation != USB_TRANSPORT_CONTROL) {
        if (r->request_type || r->request || r->value || r->index || r->length) return 0;
        if (!bytes_all_zero(r->data, 0U, sizeof(r->data))) return 0;
        if (r->operation == USB_TRANSPORT_NOOP) return !r->root_port && !r->packet_size;
        if (r->operation == USB_TRANSPORT_ATTACH) return r->root_port == 1 && !r->packet_size;
        if (r->operation == USB_TRANSPORT_EP0_PACKET)
            return !r->root_port && (r->packet_size == 8 || r->packet_size == 16
                || r->packet_size == 32 || r->packet_size == 64);
        return 0;
    }
    if (r->root_port || r->packet_size || (r->request_type & 0x60) == 0x60) return 0;
    // xHCI owns the address via Address Device, not a client SET_ADDRESS packet.
    if (r->request_type == 0 && r->request == 5) return 0;
    size_t unused = (r->request_type & 0x80) ? 0 : r->length;
    return bytes_all_zero(r->data, unused, sizeof(r->data));
}

NevaStatus usb_transport_execute(UsbTransport* t, uint64_t owner, uint64_t generation,
                                 const UsbTransportRequest* request, UsbTransportResult* result) {
    if (!t || !request || !result) return NEVA_STATUS_INVALID_ARGUMENT;
    // Snapshot before validation and before relinquishing admission to the backend.
    UsbTransportRequest snapshot = *request;
    if (!request_valid(&snapshot)) return NEVA_STATUS_INVALID_ARGUMENT;
    uint64_t flags = spinlock_acquire_irqsave(&t->lock);
    NevaStatus status = identity(t, owner, generation);
    if (status == NEVA_STATUS_OK && (t->state != USB_TRANSPORT_READY || t->cancel))
        status = NEVA_STATUS_BUSY;
    if (status == NEVA_STATUS_OK && snapshot.operation == USB_TRANSPORT_ATTACH && t->attached)
        status = NEVA_STATUS_BAD_STATE;
    if (status == NEVA_STATUS_OK && snapshot.operation >= USB_TRANSPORT_EP0_PACKET && !t->attached)
        status = NEVA_STATUS_BAD_STATE;
    if (status == NEVA_STATUS_OK && t->interrupt_packet
        && snapshot.operation != USB_TRANSPORT_INTERRUPT_POLL) status = NEVA_STATUS_BAD_STATE;
    if (status == NEVA_STATUS_OK && snapshot.operation == USB_TRANSPORT_INTERRUPT_POLL
        && (!t->interrupt_packet || snapshot.length != t->interrupt_packet)) status = NEVA_STATUS_BAD_STATE;
    if (status == NEVA_STATUS_OK && snapshot.operation == USB_TRANSPORT_INTERRUPT_CONFIGURE
        && (t->speed == 3 || (t->speed == 2 && snapshot.packet_size > 8)))
        status = NEVA_STATUS_NOT_SUPPORTED;
    if (status != NEVA_STATUS_OK) { unlock(t, flags); return status; }
    t->state = USB_TRANSPORT_EXECUTING;
    unlock(t, flags);
    UsbTransportResult output = {0};
    status = t->backend->execute(t->context, &snapshot, &output);
    if (status == NEVA_STATUS_OK && (output.actual_length > snapshot.length
        || (snapshot.operation == USB_TRANSPORT_ATTACH && (output.speed < 1 || output.speed > 3))))
        status = NEVA_STATUS_IO;
    flags = spinlock_acquire_irqsave(&t->lock);
    if (status != NEVA_STATUS_OK || t->cancel) {
        if (t->cancel) status = NEVA_STATUS_CANCELLED;
        t->state = USB_TRANSPORT_STOPPING;
        unlock(t, flags);
        return finish_stop(t) == NEVA_STATUS_OK ? status : NEVA_STATUS_IO;
    }
    if (snapshot.operation == USB_TRANSPORT_ATTACH) { t->attached = 1; t->speed = output.speed; }
    if (snapshot.operation == USB_TRANSPORT_INTERRUPT_CONFIGURE) t->interrupt_packet = snapshot.packet_size;
    t->state = USB_TRANSPORT_READY;
    if (t->completed_requests != UINT64_MAX) t->completed_requests++;
    // Publish only after completion and cancellation validation; never publish
    // unused DMA bytes or caller OUT data as device input.
    *result = (UsbTransportResult){.actual_length = output.actual_length, .speed = output.speed};
    if (((snapshot.operation == USB_TRANSPORT_CONTROL && (snapshot.request_type & 0x80))
         || snapshot.operation == USB_TRANSPORT_INTERRUPT_POLL)
        && output.actual_length > 0U) {
        __builtin_memcpy(result->data, output.data, output.actual_length);
    }
    unlock(t, flags);
    return NEVA_STATUS_OK;
}

NevaStatus usb_transport_retire(UsbTransport* t, uint64_t owner, uint64_t generation) {
    if (!t) return NEVA_STATUS_INVALID_ARGUMENT;
    uint64_t flags = spinlock_acquire_irqsave(&t->lock);
    NevaStatus status = identity(t, owner, generation);
    if (status != NEVA_STATUS_OK) { unlock(t, flags); return status; }
    t->cancel = 1;
    if (t->state != USB_TRANSPORT_READY) {
        unlock(t, flags);
        return NEVA_STATUS_WOULD_BLOCK;
    }
    t->state = USB_TRANSPORT_STOPPING;
    unlock(t, flags);
    return finish_stop(t);
}

void usb_transport_query(UsbTransport* t, UsbTransportInfo* out) {
    uint64_t flags = spinlock_acquire_irqsave(&t->lock);
    *out = (UsbTransportInfo){t->generation, t->completed_requests, t->state, t->cancel};
    unlock(t, flags);
}
