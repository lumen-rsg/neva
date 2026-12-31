#include "device_internal.h"
#if NEVA_USB_SERVICE
#include "usb_service.h"
#endif
#include "debug.h"
#include "handle.h"
#include "iommu.h"
#include "irq.h"
#include "mmu.h"
#include "vm_failure.h"

static NevaStatus retire_device(NevaDeviceObject* device,
                                uint32_t expected_generation,
                                int remove,
                                uint32_t* generation_out) {
    if (!device || !generation_out) return NEVA_STATUS_INVALID_ARGUMENT;
    uint64_t irq_state = spinlock_acquire_irqsave(&device->lock);
    if (!device->present) {
        spinlock_release(&device->lock);
        spinlock_irq_restore(irq_state);
        return NEVA_STATUS_PEER_CLOSED;
    }
    if (!remove && device_is_quarantined(device)) {
        spinlock_release(&device->lock);
        spinlock_irq_restore(irq_state);
        return NEVA_STATUS_BAD_STATE;
    }
    if (expected_generation != device->reset_generation) {
        spinlock_release(&device->lock);
        spinlock_irq_restore(irq_state);
        return NEVA_STATUS_STALE;
    }
    if (device_reset_transport(device) < 0) {
        // Transport failed to quiesce: fail closed by quarantining the device
        // and its IRQ line instead of leaving an unquiesced device reusable.
        uint32_t next_generation = device->reset_generation + 1U;
        if (next_generation == 0) next_generation = 1U;
        __atomic_store_n(&device->quarantined, 1U, __ATOMIC_RELEASE);
        __atomic_store_n(&device->reset_generation, next_generation,
                         __ATOMIC_RELEASE);
        uint64_t device_id = device->device_id;
        char name_copy[DEVICE_NAME_MAX] = { 0 };
        for (uint32_t c = 0; c < DEVICE_NAME_MAX - 1U; c++) {
            name_copy[c] = device->name[c];
        }
        spinlock_release(&device->lock);
        spinlock_irq_restore(irq_state);

        NevaIrqObject* irq = device->irq;
        DetachedIrqRefs detached = { 0 };
        if (irq) {
            irq_state = spinlock_acquire_irqsave(&irq->lock);
            device_irq_quarantine_locked(irq, next_generation, 1, 0, &detached);
            spinlock_release(&irq->lock);
            spinlock_irq_restore(irq_state);
        }
        device_irq_release_detached(&detached);
        LOG_WARN_S("security: device reset quiesce timeout; quarantined device=",
                   name_copy);
        LOG_WARN_U("security: quarantined device_id=", device_id);
        return NEVA_STATUS_IO;
    }
    uint32_t next_generation = device->reset_generation + 1U;
    if (next_generation == 0) next_generation = 1U;
    __atomic_store_n(&device->reset_generation, next_generation,
                     __ATOMIC_RELEASE);
    if (remove) {
        __atomic_store_n(&device->present, 0, __ATOMIC_RELEASE);
    }
    uint32_t generation = next_generation;
    spinlock_release(&device->lock);
    spinlock_irq_restore(irq_state);

    NevaIrqObject* irq = device->irq;
    DetachedIrqRefs detached = { 0 };
    if (irq) {
        irq_state = spinlock_acquire_irqsave(&irq->lock);
        device_irq_detach_locked(irq, generation, 0, &detached);
        spinlock_release(&irq->lock);
        spinlock_irq_restore(irq_state);
    }
    device_irq_release_detached(&detached);
    *generation_out = generation;
    return NEVA_STATUS_OK;
}

static uint64_t device_rpc_query(const NevaDeviceObject* device,
                                 const NevaMessage* message) {
    NevaDeviceInfoV1 info = {
        .magic = NEVA_DEVICE_INFO_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(info),
        .device_id = device->device_id,
        .vendor_id = device->vendor_id,
        .device_class = device->device_class,
        .flags = device->flags,
        .irq_count = device->has_irq ? 1 : 0,
        .mmio_count = device->mmio_count,
        .dma_mode = device->dma_mode,
        .reset_generation = device->reset_generation,
        .hardware_id = device->hardware_id,
    };
    return device_copy_result(message, &info, sizeof(info));
}

static uint64_t device_rpc_open_mmio(NevaDeviceObject* device,
                                     const NevaMessage* message) {
    if (!device->has_mmio || device->mmio_count == 0U) {
        return NEVA_STATUS_NOT_SUPPORTED;
    }
    NevaDeviceResourceOpenV1 request;
    NevaStatus status = device_copy_request(message, &request, sizeof(request));
    if (status != NEVA_STATUS_OK) return status;
    if (request.magic != NEVA_DEVICE_RESOURCE_OPEN_MAGIC
        || request.version != NEVA_DEVICE_ABI_VERSION
        || request.size != sizeof(request)
        || request.resource_index >= device->mmio_count
        || request.flags != 0 || request.reserved != 0
        || request.requested_rights == 0
        || (request.requested_rights
            & ~(HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
                | HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT
                | HANDLE_RIGHT_TRANSFER)) != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    const DeviceMmioRegion* reg = &device->mmio_regions[request.resource_index];
    NevaMmioObject* region = vm_failure_test_should_fail(VM_FAILURE_RESOURCE)
        ? NULL : (NevaMmioObject*)kmalloc(sizeof(*region));
    if (!region) return NEVA_STATUS_NO_MEMORY;
    NevaObject* owner_domain = (NevaObject*)message->caller->service_domain;
    uint32_t generation = 0;
    uint64_t irq_state = spinlock_acquire_irqsave(&device->lock);
    if (!device->present) {
        spinlock_release(&device->lock);
        spinlock_irq_restore(irq_state);
        kfree(region);
        return NEVA_STATUS_PEER_CLOSED;
    }
    if (device_is_quarantined(device)) {
        spinlock_release(&device->lock);
        spinlock_irq_restore(irq_state);
        kfree(region);
        return NEVA_STATUS_BAD_STATE;
    }
    if (request.expected_reset_generation != device->reset_generation) {
        spinlock_release(&device->lock);
        spinlock_irq_restore(irq_state);
        kfree(region);
        return NEVA_STATUS_STALE;
    }
    if (device_track_owner_domain_locked(device, owner_domain) < 0) {
        spinlock_release(&device->lock);
        spinlock_irq_restore(irq_state);
        kfree(region);
        return NEVA_STATUS_LIMIT_REACHED;
    }
    generation = device->reset_generation;
    spinlock_release(&device->lock);
    spinlock_irq_restore(irq_state);

    uint32_t mmio_flags = reg->flags ? reg->flags : NEVA_MMIO_FLAGS_MASK;
    if ((request.requested_rights & HANDLE_RIGHT_WRITE) == 0) {
        mmio_flags &= ~NEVA_MMIO_FLAG_WRITE;
    }
    if ((request.requested_rights & HANDLE_RIGHT_READ) == 0) {
        mmio_flags &= ~NEVA_MMIO_FLAG_READ;
    }

    object_init_typed(&region->base, &g_device_mmio_vtable,
                      NEVA_OBJECT_MMIO_REGION);
    spinlock_init(&region->lock);
    region->device = (NevaDeviceObject*)object_acquire(&device->base);
    region->owner_domain = owner_domain ? object_acquire(owner_domain) : NULL;
    region->physical_base = reg->physical_base;
    region->resource_id = (device->device_id << 8)
        | (uint64_t)(request.resource_index + 1U);
    region->byte_length = reg->byte_length;
    region->page_offset = (uint32_t)(reg->physical_base & (PAGE_SIZE - 1));
    region->flags = mmio_flags;
    region->mapping_generation = 1;
    region->reset_generation = generation;
    uint32_t rights = request.requested_rights;
    if ((rights & HANDLE_RIGHT_RPC) == 0) rights |= HANDLE_RIGHT_RPC;
    neva_handle_t handle = vm_failure_test_should_fail(VM_FAILURE_RESOURCE)
        ? NEVA_INVALID_HANDLE : process_handle_register(
              message->caller, &region->base, rights);
    if (!handle) {
        device_mmio_destroy(&region->base);
        return (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
    }
    return handle;
}

static uint64_t device_rpc_open_dma_domain(NevaDeviceObject* device,
                                           const NevaMessage* message) {
    if (device->dma_mode == NEVA_DMA_NONE) return NEVA_STATUS_NOT_SUPPORTED;
    NevaDmaDomainCreateV1 request;
    NevaStatus status = device_copy_request(message, &request, sizeof(request));
    if (status != NEVA_STATUS_OK) return status;
    if (request.magic != NEVA_DMA_DOMAIN_CREATE_MAGIC
        || request.version != NEVA_DEVICE_ABI_VERSION
        || request.size != sizeof(request)
        || request.mode_ceiling < NEVA_DMA_BOUNCE
        || request.mode_ceiling > NEVA_DMA_IOMMU
        || request.maximum_buffers == 0
        || request.maximum_buffers > DEVICE_DMA_BUFFER_LIMIT
        || request.maximum_bytes == 0
        || request.maximum_bytes > NEVA_DMA_DOMAIN_MAX_BYTES
        || request.flags != 0 || request.reserved != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaDmaDomainObject* domain =
        vm_failure_test_should_fail(VM_FAILURE_RESOURCE)
        ? NULL : (NevaDmaDomainObject*)kmalloc(sizeof(*domain));
    if (!domain) return NEVA_STATUS_NO_MEMORY;
    NevaObject* owner_domain = (NevaObject*)message->caller->service_domain;
    uint32_t generation = 0;
    uint8_t has_iommu_stream = 0;
    uint32_t iommu_stream_id = 0;
    uint64_t irq_state = spinlock_acquire_irqsave(&device->lock);
    if (!device->present) {
        spinlock_release(&device->lock);
        spinlock_irq_restore(irq_state);
        kfree(domain);
        return NEVA_STATUS_PEER_CLOSED;
    }
    if (device_is_quarantined(device)) {
        spinlock_release(&device->lock);
        spinlock_irq_restore(irq_state);
        kfree(domain);
        return NEVA_STATUS_BAD_STATE;
    }
    if (device_track_owner_domain_locked(device, owner_domain) < 0) {
        spinlock_release(&device->lock);
        spinlock_irq_restore(irq_state);
        kfree(domain);
        return NEVA_STATUS_LIMIT_REACHED;
    }
    generation = device->reset_generation;
    has_iommu_stream = device->has_iommu_stream;
    iommu_stream_id = device->iommu_stream_id;
    spinlock_release(&device->lock);
    spinlock_irq_restore(irq_state);

    // Wire the DmaDomain lifecycle to the platform IIommu backend when
    // hardware translation (IOMMU_MODE_TRANSLATE) is genuinely active.
    IIommu* iommu = iommu_default();
    const IIommuVTable* iommu_vt = iommu_vtable(iommu);
    IIommu* bound_iommu = NULL;
    uint32_t iommu_domain_id = 0U;
    uint8_t iommu_attached = 0U;
    uint32_t dma_mode = NEVA_DMA_BOUNCE;
    if (iommu && iommu_vt && iommu_vt->get_status
        && iommu_vt->create_domain && iommu_vt->destroy_domain) {
        IommuStatus iommu_status = { 0 };
        if (iommu_vt->get_status(iommu, &iommu_status) == NEVA_STATUS_OK
            && iommu_status.present
            && iommu_status.mode == IOMMU_MODE_TRANSLATE) {
            NevaStatus iommu_st =
                iommu_vt->create_domain(iommu, &iommu_domain_id);
            if (iommu_st != NEVA_STATUS_OK) {
                if (has_iommu_stream) {
                    device_untrack_owner_domain(device, owner_domain);
                    kfree(domain);
                    return (uint64_t)(int64_t)iommu_st;
                }
            } else if (has_iommu_stream) {
                NevaStatus attach_st = iommu_vt->attach_device
                    ? iommu_vt->attach_device(iommu, iommu_domain_id,
                                              iommu_stream_id)
                    : NEVA_STATUS_NOT_SUPPORTED;
                if (attach_st != NEVA_STATUS_OK) {
                    (void)iommu_vt->destroy_domain(iommu, iommu_domain_id);
                    device_untrack_owner_domain(device, owner_domain);
                    kfree(domain);
                    return (uint64_t)(int64_t)attach_st;
                }
                bound_iommu = iommu;
                iommu_attached = 1U;
                dma_mode = NEVA_DMA_IOMMU;
            } else {
                // Hardware IOMMU is translating, but this device has no
                // StreamID binding yet: track mappings in an IOMMU domain
                // while honestly reporting NEVA_DMA_BOUNCE.
                bound_iommu = iommu;
                iommu_attached = 0U;
                dma_mode = NEVA_DMA_BOUNCE;
            }
        }
    }

    object_init_typed(&domain->base, &g_device_dma_domain_vtable,
                      NEVA_OBJECT_DMA_DOMAIN);
    spinlock_init(&domain->lock);
    domain->device = (NevaDeviceObject*)object_acquire(&device->base);
    domain->owner_domain = owner_domain ? object_acquire(owner_domain) : NULL;
    domain->iommu = bound_iommu;
    domain->iommu_domain_id = iommu_domain_id;
    domain->dma_mode = dma_mode;
    domain->next_iova = DEVICE_DMA_IOMMU_IOVA_BASE;
    domain->iommu_attached = iommu_attached;
    domain->domain_id = device_allocate_identity(&g_device_next_domain_id);
    domain->maximum_bytes = request.maximum_bytes;
    domain->charged_bytes = 0;
    domain->maximum_buffers = request.maximum_buffers;
    domain->buffer_count = 0;
    domain->reset_generation = generation;
    neva_handle_t handle = vm_failure_test_should_fail(VM_FAILURE_RESOURCE)
        ? NEVA_INVALID_HANDLE : process_handle_register(
              message->caller, &domain->base,
              HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC
                  | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_ADMIN
                  | HANDLE_RIGHT_TRANSFER);
    if (!handle) {
        device_dma_domain_destroy(&domain->base);
        return (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
    }
    return handle;
}

static uint64_t device_rpc_reset(NevaDeviceObject* device,
                                 const NevaMessage* message) {
    NevaDeviceResetV1 request;
    NevaStatus status = device_copy_request(message, &request, sizeof(request));
    if (status != NEVA_STATUS_OK) return status;
    if (request.magic != NEVA_DEVICE_RESET_MAGIC
        || request.version != NEVA_DEVICE_ABI_VERSION
        || request.size != sizeof(request) || request.flags != 0
        || request.reserved[0] != 0 || request.reserved[1] != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint32_t generation = 0;
    status = retire_device(device, request.expected_reset_generation,
                           0, &generation);
    if (status == NEVA_STATUS_OK
        || (status == NEVA_STATUS_IO && device_is_quarantined(device))) {
        device_retire_mappings(device);
    }
    return status == NEVA_STATUS_OK ? generation : (uint64_t)(int64_t)status;
}

static uint64_t device_rpc_remove(NevaDeviceObject* device,
                                  const NevaMessage* message) {
    NevaDeviceRemoveV1 request;
    NevaStatus status = device_copy_request(message, &request, sizeof(request));
    if (status != NEVA_STATUS_OK) return status;
    if (request.magic != NEVA_DEVICE_REMOVE_MAGIC
        || request.version != NEVA_DEVICE_ABI_VERSION
        || request.size != sizeof(request) || request.flags != 0
        || request.reserved0 != 0 || request.reserved1 != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint64_t catalog_state = spinlock_acquire_irqsave(&g_device_catalog.lock);
    if (request.expected_catalog_generation != g_device_catalog.generation) {
        spinlock_release(&g_device_catalog.lock);
        spinlock_irq_restore(catalog_state);
        return NEVA_STATUS_STALE;
    }
    uint32_t ignored_generation = 0;
    status = retire_device(device, request.expected_reset_generation,
                           1, &ignored_generation);
    if (status == NEVA_STATUS_OK) {
        if (g_device_catalog.published_count > 0) g_device_catalog.published_count--;
        g_device_catalog.generation++;
        if (g_device_catalog.generation == 0) g_device_catalog.generation++;
    }
    uint32_t catalog_generation = g_device_catalog.generation;
    spinlock_release(&g_device_catalog.lock);
    spinlock_irq_restore(catalog_state);
    if (status == NEVA_STATUS_OK
        || (status == NEVA_STATUS_IO && device_is_quarantined(device))) {
        device_retire_mappings(device);
    }
    return status == NEVA_STATUS_OK
        ? catalog_generation : (uint64_t)(int64_t)status;
}

static uint64_t device_rpc_open_irq(NevaDeviceObject* device,
                                    const NevaMessage* message) {
    if (!device->has_irq || !device->irq) return NEVA_STATUS_NOT_SUPPORTED;
    NevaDeviceResourceOpenV1 request = { 0 };
    NevaStatus status = device_copy_request(message, &request, sizeof(request));
    if (status != NEVA_STATUS_OK) return status;
    if (request.magic != NEVA_DEVICE_RESOURCE_OPEN_MAGIC
        || request.version != NEVA_DEVICE_ABI_VERSION
        || request.size != sizeof(request) || request.resource_index != 0
        || request.flags != 0 || request.reserved != 0
        || request.requested_rights == 0
        || (request.requested_rights
            & ~(HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
                | HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT
                | HANDLE_RIGHT_ADMIN | HANDLE_RIGHT_TRANSFER)) != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint64_t dev_state = spinlock_acquire_irqsave(&device->lock);
    if (!device->present) {
        spinlock_release(&device->lock);
        spinlock_irq_restore(dev_state);
        return NEVA_STATUS_PEER_CLOSED;
    }
    if (device_is_quarantined(device)) {
        spinlock_release(&device->lock);
        spinlock_irq_restore(dev_state);
        return NEVA_STATUS_BAD_STATE;
    }
    if (request.expected_reset_generation != device->reset_generation) {
        spinlock_release(&device->lock);
        spinlock_irq_restore(dev_state);
        return NEVA_STATUS_STALE;
    }
    uint32_t generation = device->reset_generation;
    spinlock_release(&device->lock);
    spinlock_irq_restore(dev_state);

    NevaIrqObject* irq = device->irq;
    uint64_t irq_state = spinlock_acquire_irqsave(&irq->lock);
    if (device_irq_is_quarantined(irq)) {
        spinlock_release(&irq->lock);
        spinlock_irq_restore(irq_state);
        return NEVA_STATUS_BAD_STATE;
    }
    if (!irq->registered) {
        if (irq_register(irq->intid, device_irq_handler, irq) < 0) {
            spinlock_release(&irq->lock);
            spinlock_irq_restore(irq_state);
            return NEVA_STATUS_BUSY;
        }
        irq->registered = 1;
    }
    spinlock_release(&irq->lock);
    spinlock_irq_restore(irq_state);
    NevaIrqHandleObject* capability =
        vm_failure_test_should_fail(VM_FAILURE_RESOURCE)
        ? NULL : (NevaIrqHandleObject*)kmalloc(sizeof(*capability));
    if (!capability) return NEVA_STATUS_NO_MEMORY;
    dev_state = spinlock_acquire_irqsave(&device->lock);
    int still_current = device->present && !device_is_quarantined(device)
        && device->reset_generation == generation;
    spinlock_release(&device->lock);
    spinlock_irq_restore(dev_state);
    if (!still_current) {
        kfree(capability);
        return NEVA_STATUS_STALE;
    }
    object_init_typed(&capability->base, &g_device_irq_vtable, NEVA_OBJECT_IRQ);
    capability->source = (NevaIrqObject*)object_acquire(&irq->base);
    capability->reset_generation = generation;
    neva_handle_t handle = vm_failure_test_should_fail(VM_FAILURE_RESOURCE)
        ? NEVA_INVALID_HANDLE : process_handle_register(
              message->caller, &capability->base,
              request.requested_rights);
    if (!handle) {
        device_irq_handle_destroy(&capability->base);
        return (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
    }
    return handle;
}

static uint64_t device_rpc(NevaObject* object, const NevaMessage* message) {
    NevaDeviceObject* device = (NevaDeviceObject*)object;
    if (!message || !message->caller) return NEVA_STATUS_INVALID_ARGUMENT;
    if (!device->present) return NEVA_STATUS_PEER_CLOSED;
    if (message->method == DEVICE_RPC_QUERY) {
        return device_rpc_query(device, message);
    }
    if (device->is_usb) {
#if NEVA_USB_SERVICE
        if (message->method == DEVICE_RPC_OPEN_USB) return usb_service_open(message);
#endif
        return NEVA_STATUS_NOT_SUPPORTED;
    }
    switch (message->method) {
    case DEVICE_RPC_OPEN_MMIO:
        return device_rpc_open_mmio(device, message);
    case DEVICE_RPC_OPEN_DMA_DOMAIN:
        return device_rpc_open_dma_domain(device, message);
    case DEVICE_RPC_RESET:
        return device_rpc_reset(device, message);
    case DEVICE_RPC_REMOVE:
        return device_rpc_remove(device, message);
    case DEVICE_RPC_OPEN_IRQ:
        return device_rpc_open_irq(device, message);
    default:
        return NEVA_STATUS_NOT_SUPPORTED;
    }
}

const INevaObjectVTable g_device_vtable = {
    .destroy = NULL,
    .get_type = NULL,
    .rpc = device_rpc,
};
