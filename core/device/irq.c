#include "device_internal.h"
#if NEVA_USB_SERVICE
#include "usb_service.h"
#endif
#include "debug.h"
#include "handle.h"
#include "irq_controller.h"

void device_irq_detach_locked(NevaIrqObject* irq, uint32_t new_reset_gen,
                              int defer_release, DetachedIrqRefs* out) {
    if (defer_release) {
        irq->retired_event = irq->event;
        __atomic_store_n(&irq->retired_domain, irq->owner_domain,
                         __ATOMIC_RELEASE);
        if (out) *out = (DetachedIrqRefs){ 0 };
    } else {
        if (out) {
            *out = (DetachedIrqRefs){
                .event = irq->event,
                .domain = irq->owner_domain,
                .retired_event = irq->retired_event,
                .retired_domain = irq->retired_domain,
            };
        }
        irq->retired_event = NULL;
        __atomic_store_n(&irq->retired_domain, NULL, __ATOMIC_RELEASE);
    }
    irq->event = NULL;
    __atomic_store_n(&irq->owner_domain, NULL, __ATOMIC_RELEASE);
    __atomic_store_n(&irq->bound, 0U, __ATOMIC_RELEASE);
    irq->masked = 1;
    irq->generation++;
    if (irq->generation == 0) irq->generation++;
    irq->reset_generation = new_reset_gen;
    irq_controller_disable_line(irq->intid);
}

void device_irq_quarantine_locked(NevaIrqObject* irq, uint32_t new_reset_gen,
                                  int detach_active, int defer_release,
                                  DetachedIrqRefs* out) {
    if (!irq) return;
    __atomic_store_n(&irq->quarantined, 1U, __ATOMIC_RELEASE);
    if (detach_active || !defer_release) {
        device_irq_detach_locked(irq, new_reset_gen, defer_release, out);
        return;
    }
    if (out) *out = (DetachedIrqRefs){ 0 };
    irq->masked = 1;
    irq->generation++;
    if (irq->generation == 0) irq->generation++;
    irq->reset_generation = new_reset_gen;
    irq_controller_disable_line(irq->intid);
}

void device_irq_release_detached(const DetachedIrqRefs* refs) {
    if (!refs) return;
    if (refs->event) object_release(&refs->event->base);
    object_release(refs->domain);
    if (refs->retired_event) object_release(&refs->retired_event->base);
    object_release(refs->retired_domain);
}

void device_irq_handler(uint32_t intid, void* context) {
    NevaIrqObject* irq = (NevaIrqObject*)context;
    if (!irq || irq->intid != intid) return;
    NevaEvent* event = NULL;
    int mask = 0;
    uint64_t irq_state = spinlock_acquire_irqsave(&irq->lock);
    if (device_irq_is_quarantined(irq)) {
        irq->masked = 1;
        mask = 1;
    } else if (irq->bound
               && device_generation_current(irq->device,
                                            irq->reset_generation)) {
        irq->observed_count++;
        if (irq->observed_count == 0) irq->observed_count++;
        if ((irq->flags & NEVA_IRQ_FLAG_MASK_ON_DELIVERY) != 0) {
            irq->masked = 1;
            mask = 1;
        }
        event = irq->event
            ? (NevaEvent*)object_acquire(&irq->event->base) : NULL;
    }
    if (mask) irq_controller_disable_line(intid);
    spinlock_release(&irq->lock);
    spinlock_irq_restore(irq_state);
    if (event) {
        (void)event_signal(event, 1);
        object_release(&event->base);
    }
}

void device_resource_domain_stopped(NevaObject* domain) {
    if (!domain) return;
#if NEVA_USB_SERVICE
    usb_service_domain_stopped(domain);
#endif
    for (uint32_t i = 0; i < g_device_catalog.device_count; i++) {
        NevaDeviceObject* device = g_device_catalog.devices[i];
        if (!device) continue;
        NevaIrqObject* irq = device->irq;
        int maybe_irq = irq
            && __atomic_load_n(&irq->owner_domain, __ATOMIC_ACQUIRE) == domain;
        int maybe_res = __atomic_load_n(&device->active_owner_count,
                                        __ATOMIC_ACQUIRE) != 0U;
        if (!maybe_irq && !maybe_res) continue;
        uint64_t device_state = spinlock_acquire_irqsave(&device->lock);
        if (irq) spinlock_acquire(&irq->lock);
        // A replacement bind drains the prior deferred pair before it can own
        // this IRQ, so these slots are empty for the one current owner.
        int owns_irq = irq && irq->owner_domain == domain
            && !irq->retired_event && !irq->retired_domain;
        int owns_resource = device_owner_domain_active_locked(device, domain);
        int quarantined_now = 0;
        uint64_t quarantined_device_id = 0;
        uint32_t quarantined_intid = 0;
        int quarantined_has_irq = 0;
        char quarantined_name[DEVICE_NAME_MAX] = { 0 };
        if (owns_irq || owns_resource) {
            // Driver death is a DMA ownership boundary. Quiesce the transport
            // before the reaper can release the domain's buffers or mappings,
            // even when the driver never bound (or already unbound) an IRQ.
            // If quiesce fails or times out, NEVER panic EL1: fail closed by
            // quarantining the device/IRQ slot and masking the interrupt line
            // so a wedged or compromised EL0 driver cannot crash the kernel.
            int quiesce_failed =
                device->quiesce && device_reset_transport(device) < 0;
            uint32_t next_generation = device->reset_generation + 1U;
            if (next_generation == 0) next_generation = 1U;
            __atomic_store_n(&device->reset_generation, next_generation,
                             __ATOMIC_RELEASE);
            __atomic_store_n(&device->pending_mapping_retire, 1U,
                             __ATOMIC_RELEASE);
            if (owns_resource) {
                device_owner_domain_mark_retired_locked(device, domain);
            }
            if (quiesce_failed) {
                __atomic_store_n(&device->quarantined, 1U, __ATOMIC_RELEASE);
                if (irq) {
                    device_irq_quarantine_locked(irq, device->reset_generation,
                                                 owns_irq, 1, NULL);
                    quarantined_intid = irq->intid;
                    quarantined_has_irq = 1;
                }
                quarantined_now = 1;
                quarantined_device_id = device->device_id;
                for (uint32_t c = 0; c < DEVICE_NAME_MAX - 1U; c++) {
                    quarantined_name[c] = device->name[c];
                }
                quarantined_name[DEVICE_NAME_MAX - 1U] = '\0';
            } else if (owns_irq) {
                device_irq_detach_locked(irq, device->reset_generation, 1, NULL);
            }
        }
        if (irq) spinlock_release(&irq->lock);
        spinlock_release(&device->lock);
        spinlock_irq_restore(device_state);
        if (quarantined_now) {
            LOG_WARN_S("security: device quiesce timeout; quarantined device=",
                       quarantined_name);
            LOG_WARN_U("security: quarantined device_id=",
                       quarantined_device_id);
            if (quarantined_has_irq) {
                LOG_WARN_U("security: disabled & quarantined irq intid=",
                           quarantined_intid);
            }
        }
    }
}

void device_resource_domain_released(NevaObject* domain) {
    if (!domain) return;
    for (uint32_t i = 0; i < g_device_catalog.device_count; i++) {
        NevaDeviceObject* device = g_device_catalog.devices[i];
        if (!device) continue;
        NevaIrqObject* irq = device->irq;
        if (irq
            && __atomic_load_n(&irq->retired_domain, __ATOMIC_ACQUIRE)
                   == domain) {
            DetachedIrqRefs detached = { 0 };
            uint64_t irq_state = spinlock_acquire_irqsave(&irq->lock);
            if (irq->retired_domain == domain) {
                detached.retired_event = irq->retired_event;
                detached.retired_domain = irq->retired_domain;
                irq->retired_event = NULL;
                __atomic_store_n(&irq->retired_domain, NULL, __ATOMIC_RELEASE);
            }
            spinlock_release(&irq->lock);
            spinlock_irq_restore(irq_state);
            device_irq_release_detached(&detached);
        }
        if (__atomic_load_n(&device->pending_mapping_retire,
                            __ATOMIC_ACQUIRE) != 0U) {
            int retire_maps = 0;
            uint64_t dev_state = spinlock_acquire_irqsave(&device->lock);
            if (device->pending_mapping_retire) {
                __atomic_store_n(&device->pending_mapping_retire, 0U,
                                 __ATOMIC_RELEASE);
                retire_maps = 1;
            }
            spinlock_release(&device->lock);
            spinlock_irq_restore(dev_state);
            if (retire_maps) {
                device_retire_mappings(device);
            }
        }
    }
}

static uint64_t irq_rpc_query(NevaIrqObject* irq, const NevaMessage* message) {
    NevaIrqInfoV1 info = {
        .magic = NEVA_IRQ_INFO_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(info),
        .intid = irq->intid,
        .trigger = irq->device->level_irq ? NEVA_IRQ_LEVEL : NEVA_IRQ_EDGE,
        .polarity = NEVA_IRQ_ACTIVE_HIGH,
        .generation = irq->generation,
        .flags = NEVA_IRQ_FLAG_MASK_ON_DELIVERY,
    };
    return device_copy_result(message, &info, sizeof(info));
}

static uint64_t irq_rpc_bind_event(NevaIrqObject* irq,
                                   const NevaMessage* message) {
    NevaIrqBindV1 request = { 0 };
    NevaStatus status = device_copy_request(message, &request, sizeof(request));
    if (status != NEVA_STATUS_OK) return status;
    if (request.magic != NEVA_IRQ_BIND_MAGIC
        || request.version != NEVA_DEVICE_ABI_VERSION
        || request.size != sizeof(request)
        || request.expected_generation != irq->generation
        || (request.flags & ~NEVA_IRQ_FLAGS_MASK) != 0
        || request.reserved0 != 0 || request.reserved1 != 0
        || !message->caller->service_domain) {
        return request.expected_generation != irq->generation
            ? NEVA_STATUS_STALE : NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaObject* event_object = process_handle_acquire_typed(
        message->caller, request.event_handle, HANDLE_RIGHT_WRITE,
        NEVA_OBJECT_EVENT, NULL);
    if (!event_object) return NEVA_STATUS_BAD_HANDLE;

    NevaObject* domain = (NevaObject*)message->caller->service_domain;
    uint64_t irq_state = spinlock_acquire_irqsave(&irq->lock);
    DetachedIrqRefs detached = {
        .retired_event = irq->retired_event,
        .retired_domain = irq->retired_domain,
    };
    irq->retired_event = NULL;
    __atomic_store_n(&irq->retired_domain, NULL, __ATOMIC_RELEASE);
    if (device_irq_is_quarantined(irq)) {
        irq->masked = 1;
        irq_controller_disable_line(irq->intid);
        spinlock_release(&irq->lock);
        spinlock_irq_restore(irq_state);
        device_irq_release_detached(&detached);
        object_release(event_object);
        return NEVA_STATUS_BAD_STATE;
    }
    if (irq->bound && irq->owner_domain != domain) {
        spinlock_release(&irq->lock);
        spinlock_irq_restore(irq_state);
        device_irq_release_detached(&detached);
        object_release(event_object);
        return NEVA_STATUS_BUSY;
    }
    detached.event = irq->event;
    detached.domain = irq->owner_domain;
    __atomic_store_n(&irq->owner_domain, object_acquire(domain),
                     __ATOMIC_RELEASE);
    irq->event = (NevaEvent*)event_object;
    irq->flags = request.flags;
    __atomic_store_n(&irq->bound, 1U, __ATOMIC_RELEASE);
    irq->masked = 0;
    irq->observed_count = 0;
    irq->generation++;
    if (irq->generation == 0) irq->generation++;
    uint32_t generation = irq->generation;
    // Publish hardware and ownership together; an old disable must never
    // run after a replacement provider has completed its new bind.
    irq_controller_enable_line(irq->intid, 0xA0, irq->device->level_irq);
    spinlock_release(&irq->lock);
    spinlock_irq_restore(irq_state);
    device_irq_release_detached(&detached);
    return generation;
}

static uint64_t irq_rpc_control(NevaIrqObject* irq,
                                const NevaMessage* message) {
    NevaResourceGenerationV1 request = { 0 };
    NevaStatus status = device_copy_request(message, &request, sizeof(request));
    if (status != NEVA_STATUS_OK) return status;
    if (request.magic != NEVA_RESOURCE_GENERATION_MAGIC
        || request.version != NEVA_DEVICE_ABI_VERSION
        || request.size != sizeof(request) || request.flags != 0
        || request.reserved[0] != 0 || request.reserved[1] != 0
        || request.expected_generation != irq->generation) {
        return request.expected_generation != irq->generation
            ? NEVA_STATUS_STALE : NEVA_STATUS_INVALID_ARGUMENT;
    }
    DetachedIrqRefs detached = { 0 };
    uint64_t irq_state = spinlock_acquire_irqsave(&irq->lock);
    if (device_irq_is_quarantined(irq)) {
        irq->masked = 1;
        irq_controller_disable_line(irq->intid);
        spinlock_release(&irq->lock);
        spinlock_irq_restore(irq_state);
        return NEVA_STATUS_BAD_STATE;
    }
    if (irq->owner_domain != (NevaObject*)message->caller->service_domain) {
        spinlock_release(&irq->lock);
        spinlock_irq_restore(irq_state);
        return NEVA_STATUS_ACCESS_DENIED;
    }
    if (message->method == IRQ_RPC_UNBIND) {
        detached.event = irq->event;
        detached.domain = irq->owner_domain;
        irq->event = NULL;
        __atomic_store_n(&irq->owner_domain, NULL, __ATOMIC_RELEASE);
        __atomic_store_n(&irq->bound, 0U, __ATOMIC_RELEASE);
        irq->masked = 1;
        irq->generation++;
        if (irq->generation == 0) irq->generation++;
    } else {
        if (!irq->bound) {
            spinlock_release(&irq->lock);
            spinlock_irq_restore(irq_state);
            return NEVA_STATUS_BAD_STATE;
        }
        irq->masked = message->method == IRQ_RPC_MASK;
    }
    if (irq->masked) irq_controller_disable_line(irq->intid);
    else irq_controller_unmask_line(irq->intid);
    spinlock_release(&irq->lock);
    spinlock_irq_restore(irq_state);
    device_irq_release_detached(&detached);
    return NEVA_STATUS_OK;
}

static uint64_t irq_rpc_complete(NevaIrqObject* irq,
                                 const NevaMessage* message) {
    NevaIrqCompleteV1 request = { 0 };
    NevaStatus status = device_copy_request(message, &request, sizeof(request));
    if (status != NEVA_STATUS_OK) return status;
    uint64_t irq_state = spinlock_acquire_irqsave(&irq->lock);
    if (device_irq_is_quarantined(irq)) {
        irq->masked = 1;
        irq_controller_disable_line(irq->intid);
        spinlock_release(&irq->lock);
        spinlock_irq_restore(irq_state);
        return NEVA_STATUS_BAD_STATE;
    }
    int valid = request.magic == NEVA_IRQ_COMPLETE_MAGIC
        && request.version == NEVA_DEVICE_ABI_VERSION
        && request.size == sizeof(request) && request.reserved0 == 0
        && request.reserved1 == 0
        && request.expected_generation == irq->generation
        && request.observed_count == irq->observed_count
        && irq->bound && irq->masked
        && irq->owner_domain == (NevaObject*)message->caller->service_domain;
    if (valid) {
        irq->masked = 0;
        irq_controller_unmask_line(irq->intid);
    }
    spinlock_release(&irq->lock);
    spinlock_irq_restore(irq_state);
    return valid ? NEVA_STATUS_OK : NEVA_STATUS_STALE;
}

static uint64_t irq_rpc(NevaObject* object, const NevaMessage* message) {
    NevaIrqHandleObject* handle = (NevaIrqHandleObject*)object;
    NevaIrqObject* irq = handle->source;
    if (!message || !message->caller) return NEVA_STATUS_INVALID_ARGUMENT;
    if (device_irq_is_quarantined(irq) && message->method != IRQ_RPC_QUERY) {
        return NEVA_STATUS_BAD_STATE;
    }
    if (!device_generation_current(irq->device, handle->reset_generation)) {
        return NEVA_STATUS_STALE;
    }
    switch (message->method) {
    case IRQ_RPC_QUERY:
        return irq_rpc_query(irq, message);
    case IRQ_RPC_BIND_EVENT:
        return irq_rpc_bind_event(irq, message);
    case IRQ_RPC_UNBIND:
    case IRQ_RPC_MASK:
    case IRQ_RPC_UNMASK:
        return irq_rpc_control(irq, message);
    case IRQ_RPC_COMPLETE:
        return irq_rpc_complete(irq, message);
    default:
        return NEVA_STATUS_NOT_SUPPORTED;
    }
}

void device_irq_handle_destroy(NevaObject* object) {
    NevaIrqHandleObject* handle = (NevaIrqHandleObject*)object;
    object_release(&handle->source->base);
    kfree(handle);
}

const INevaObjectVTable g_device_irq_vtable = {
    .destroy = device_irq_handle_destroy,
    .get_type = NULL,
    .rpc = irq_rpc,
};

const INevaObjectVTable g_device_irq_source_vtable = {
    .destroy = NULL,
    .get_type = NULL,
    .rpc = NULL,
};
