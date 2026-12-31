#include "device_internal.h"
#include "handle.h"
#include "user_access.h"
#include "vm_failure.h"

NevaDeviceCatalogObject g_device_catalog;
NevaDeviceObject g_device_table[DEVICE_CATALOG_LIMIT];
NevaIrqObject g_device_irqs[DEVICE_CATALOG_LIMIT];
SpinLock g_device_identity_lock;
uint64_t g_device_next_domain_id = 1;
uint64_t g_device_next_buffer_id = 1;

static NevaDeviceObject* catalog_visible_device(
    const NevaDeviceCatalogObject* catalog, uint16_t visible_index) {
    uint16_t seen = 0;
    for (uint16_t i = 0; i < catalog->device_count; i++) {
        NevaDeviceObject* device = catalog->devices[i];
        if (!device->present) continue;
        if (seen++ == visible_index) return device;
    }
    return NULL;
}

static uint64_t catalog_rpc_query(NevaDeviceCatalogObject* catalog,
                                  const NevaMessage* message) {
    uint64_t catalog_state = spinlock_acquire_irqsave(&catalog->lock);
    NevaDeviceCatalogInfoV1 info = {
        .magic = NEVA_DEVICE_CATALOG_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(info),
        .generation = catalog->generation,
        .device_count = catalog->published_count,
        .maximum_devices = NEVA_DEVICE_CATALOG_MAX,
    };
    spinlock_release(&catalog->lock);
    spinlock_irq_restore(catalog_state);
    return device_copy_result(message, &info, sizeof(info));
}

static uint64_t catalog_rpc_list(NevaDeviceCatalogObject* catalog,
                                 const NevaMessage* message) {
    if (message->arg1 < sizeof(NevaDeviceCatalogListV1)
        || message->arg1 > sizeof(NevaDeviceCatalogListV1)
                            + DEVICE_CATALOG_LIMIT
                                * sizeof(NevaDeviceCatalogEntryV1)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaDeviceCatalogListV1 request = { 0 };
    if (copy_from_rpc(message, &request, (uintptr_t)message->arg0,
                      sizeof(request)) < 0
        || request.magic != NEVA_DEVICE_CATALOG_LIST_MAGIC
        || request.version != NEVA_DEVICE_ABI_VERSION
        || request.size != sizeof(request) || request.flags != 0
        || request.reserved0 != 0 || request.reserved1 != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaDeviceCatalogEntryV1 stack_entries[16] = { 0 };
    NevaDeviceCatalogEntryV1* heap_entries = NULL;
    NevaDeviceCatalogEntryV1* entries = stack_entries;
    uint64_t catalog_state = spinlock_acquire_irqsave(&catalog->lock);
    if (request.expected_generation != catalog->generation) {
        spinlock_release(&catalog->lock);
        spinlock_irq_restore(catalog_state);
        return NEVA_STATUS_STALE;
    }
    if (request.start_index > catalog->published_count) {
        spinlock_release(&catalog->lock);
        spinlock_irq_restore(catalog_state);
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint16_t count = catalog->published_count - request.start_index;
    if (count > request.entry_capacity
        || message->arg1 < sizeof(request)
                         + (uint64_t)count
                             * sizeof(NevaDeviceCatalogEntryV1)) {
        request.entry_count = count;
        spinlock_release(&catalog->lock);
        spinlock_irq_restore(catalog_state);
        (void)copy_to_rpc(message, (uintptr_t)message->arg0,
                          &request, sizeof(request));
        return NEVA_STATUS_LIMIT_REACHED;
    }
    if (count > 16U) {
        spinlock_release(&catalog->lock);
        spinlock_irq_restore(catalog_state);
        heap_entries = (NevaDeviceCatalogEntryV1*)kmalloc(
            (size_t)count * sizeof(NevaDeviceCatalogEntryV1));
        if (!heap_entries) return NEVA_STATUS_NO_MEMORY;
        entries = heap_entries;
        catalog_state = spinlock_acquire_irqsave(&catalog->lock);
        if (request.expected_generation != catalog->generation) {
            spinlock_release(&catalog->lock);
            spinlock_irq_restore(catalog_state);
            kfree(heap_entries);
            return NEVA_STATUS_STALE;
        }
        if (request.start_index > catalog->published_count
            || (uint16_t)(catalog->published_count - request.start_index) != count) {
            spinlock_release(&catalog->lock);
            spinlock_irq_restore(catalog_state);
            kfree(heap_entries);
            return NEVA_STATUS_STALE;
        }
    }
    uint16_t visible = 0;
    uint16_t written = 0;
    for (uint16_t slot = 0;
         slot < catalog->device_count && written < count; slot++) {
        NevaDeviceObject* device = catalog->devices[slot];
        if (!device->present) continue;
        if (visible++ < request.start_index) continue;
        NevaDeviceCatalogEntryV1* out = &entries[written++];
        for (uint32_t c = 0; c < sizeof(out->name) && c < DEVICE_NAME_MAX; c++) {
            out->name[c] = device->name[c];
        }
        out->device_id = device->device_id;
        out->device_class = device->device_class;
        out->flags = device->flags;
        out->irq_count = device->has_irq ? 1 : 0;
        out->mmio_count = (uint16_t)device->mmio_count;
        out->dma_mode = device->dma_mode;
        out->vendor_id = device->vendor_id;
        out->hardware_id = device->hardware_id;
    }
    if (written != count) {
        spinlock_release(&catalog->lock);
        spinlock_irq_restore(catalog_state);
        if (heap_entries) kfree(heap_entries);
        return NEVA_STATUS_BAD_STATE;
    }
    request.entry_count = count;
    spinlock_release(&catalog->lock);
    spinlock_irq_restore(catalog_state);
    NevaStatus copy_status = NEVA_STATUS_OK;
    if (copy_to_rpc(message, (uintptr_t)message->arg0,
                    &request, sizeof(request)) < 0
        || (count > 0U
            && copy_to_rpc(message,
                           (uintptr_t)message->arg0 + sizeof(request),
                           entries, (size_t)count * sizeof(entries[0])) < 0)) {
        copy_status = NEVA_STATUS_FAULT;
    }
    if (heap_entries) kfree(heap_entries);
    return copy_status;
}

static uint64_t catalog_rpc_open(NevaDeviceCatalogObject* catalog,
                                 const NevaMessage* message) {
    NevaDeviceCatalogOpenV1 request;
    NevaStatus status = device_copy_request(message, &request, sizeof(request));
    if (status != NEVA_STATUS_OK) return status;
    if (request.magic != NEVA_DEVICE_CATALOG_OPEN_MAGIC
        || request.version != NEVA_DEVICE_ABI_VERSION
        || request.size != sizeof(request) || request.flags != 0
        || request.reserved != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint64_t catalog_state = spinlock_acquire_irqsave(&catalog->lock);
    if (request.expected_generation != catalog->generation) {
        spinlock_release(&catalog->lock);
        spinlock_irq_restore(catalog_state);
        return NEVA_STATUS_STALE;
    }
    NevaDeviceObject* device = catalog_visible_device(
        catalog, request.entry_index);
    if (!device) {
        spinlock_release(&catalog->lock);
        spinlock_irq_restore(catalog_state);
        return NEVA_STATUS_NOT_FOUND;
    }
    if (request.expected_device_id != device->device_id) {
        spinlock_release(&catalog->lock);
        spinlock_irq_restore(catalog_state);
        return NEVA_STATUS_STALE;
    }
    uint32_t allowed = HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
        | HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_ADMIN
        | HANDLE_RIGHT_TRANSFER;
    if (request.requested_rights == 0
        || (request.requested_rights & ~allowed) != 0) {
        spinlock_release(&catalog->lock);
        spinlock_irq_restore(catalog_state);
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaObject* retained = object_acquire(&device->base);
    spinlock_release(&catalog->lock);
    spinlock_irq_restore(catalog_state);
    neva_handle_t handle = vm_failure_test_should_fail(VM_FAILURE_RESOURCE)
        ? NEVA_INVALID_HANDLE : process_handle_register(
              message->caller, retained, request.requested_rights);
    object_release(retained);
    return handle ? handle : (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
}

static uint64_t catalog_rpc(NevaObject* object, const NevaMessage* message) {
    NevaDeviceCatalogObject* catalog = (NevaDeviceCatalogObject*)object;
    if (!message || !message->caller) return NEVA_STATUS_INVALID_ARGUMENT;
    switch (message->method) {
    case DEVICE_CATALOG_RPC_QUERY:
        return catalog_rpc_query(catalog, message);
    case DEVICE_CATALOG_RPC_LIST:
        return catalog_rpc_list(catalog, message);
    case DEVICE_CATALOG_RPC_OPEN:
        return catalog_rpc_open(catalog, message);
    default:
        return NEVA_STATUS_NOT_SUPPORTED;
    }
}

static const INevaObjectVTable catalog_vtable = {
    .destroy = NULL,
    .get_type = NULL,
    .rpc = catalog_rpc,
};

static void format_device_name(char* out, const char* prefix, uint32_t index) {
    char digits[12];
    uint32_t digit_count = 0;
    uint32_t value = index;
    do {
        digits[digit_count++] = (char)('0' + (value % 10U));
        value /= 10U;
    } while (value > 0U && digit_count < sizeof(digits));

    uint32_t max_prefix = (DEVICE_NAME_MAX - 1U) > digit_count
        ? (DEVICE_NAME_MAX - 1U) - digit_count : 0U;
    uint32_t len = 0;
    if (prefix) {
        while (prefix[len] != '\0' && len < max_prefix) {
            out[len] = prefix[len];
            len++;
        }
    }
    while (digit_count > 0U && len < DEVICE_NAME_MAX - 1U) {
        out[len++] = digits[--digit_count];
    }
    out[len] = '\0';
}

static void irq_object_init(NevaIrqObject* irq, NevaDeviceObject* device,
                            uint32_t intid) {
    object_init_typed(&irq->base, &g_device_irq_source_vtable, NEVA_OBJECT_IRQ);
    spinlock_init(&irq->lock);
    irq->device = device;
    irq->intid = intid;
    irq->generation = 1;
    irq->reset_generation = 1;
    irq->event = NULL;
    irq->owner_domain = NULL;
    irq->retired_event = NULL;
    irq->retired_domain = NULL;
    irq->observed_count = 0;
    irq->flags = 0;
    irq->registered = 0;
    irq->bound = 0;
    irq->masked = 1;
}

static void device_object_init(NevaDeviceObject* device,
                               const DeviceDescriptor* desc,
                               NevaIrqObject* irq) {
    object_init_typed(&device->base, &g_device_vtable, NEVA_OBJECT_DEVICE);
    spinlock_init(&device->lock);
    format_device_name(device->name, desc->name, desc->instance_index);
    device->mmio_base = desc->mmio_base;
    device->mmio_bytes = desc->mmio_bytes;
    device->mmio_count = 0;
    if (desc->mmio_count > 0U) {
        uint32_t n = desc->mmio_count < NEVA_DEVICE_MMIO_MAX
            ? desc->mmio_count : NEVA_DEVICE_MMIO_MAX;
        for (uint32_t i = 0; i < n; i++) {
            device->mmio_regions[i] = desc->mmio_regions[i];
        }
        device->mmio_count = n;
        device->mmio_base = desc->mmio_regions[0].physical_base;
        device->mmio_bytes = desc->mmio_regions[0].byte_length;
        device->has_mmio = 1;
    } else if (desc->has_mmio) {
        device->mmio_regions[0] = (DeviceMmioRegion){
            .physical_base = desc->mmio_base,
            .byte_length = desc->mmio_bytes,
            .flags = NEVA_MMIO_FLAGS_MASK,
        };
        device->mmio_count = 1U;
        device->has_mmio = 1;
    } else {
        device->has_mmio = 0;
    }
    device->device_id = desc->device_id;
    device->vendor_id = desc->vendor_id;
    device->hardware_id = desc->hardware_id;
    device->device_class = desc->device_class;
    device->dma_mode = desc->dma_mode;
    device->flags = desc->flags;
    device->reset_generation = 1;
    device->present = 1;
    device->has_irq = desc->has_irq;
    device->level_irq = desc->level_irq;
    device->is_usb = desc->is_usb;
    device->transport_context = desc->transport_context;
    device->quiesce = desc->quiesce;
    device->access = desc->access;
    device->irq = irq;
}

void device_resource_init_empty(void) {
    spinlock_init(&g_device_identity_lock);
    object_init_typed(&g_device_catalog.base, &catalog_vtable,
                      NEVA_OBJECT_DEVICE_CATALOG);
    spinlock_init(&g_device_catalog.lock);
    g_device_catalog.generation = 1;
    g_device_catalog.device_count = 0;
    g_device_catalog.published_count = 0;
    (void)object_acquire(&g_device_catalog.base); // Boot-lifetime catalog registry.
}

// Retained for tools/check_kernel_service_boundary.py under LTO.
__attribute__((used)) int device_resource_register(const DeviceDescriptor* descriptor) {
    if (!descriptor || g_device_catalog.device_count >= DEVICE_CATALOG_LIMIT) {
        return -1;
    }
    uint16_t slot = g_device_catalog.device_count;
    NevaDeviceObject* device = &g_device_table[slot];
    NevaIrqObject* irq = NULL;
    if (descriptor->has_irq) {
        irq = &g_device_irqs[slot];
        irq_object_init(irq, device, descriptor->intid);
        (void)object_acquire(&irq->base);
    }
    device_object_init(device, descriptor, irq);
    g_device_catalog.devices[slot] =
        (NevaDeviceObject*)object_acquire(&device->base);
    g_device_catalog.device_count++;
    g_device_catalog.published_count++;
    return 0;
}

NevaObject* device_resource_catalog(void) {
    return &g_device_catalog.base;
}
