#include "kernel_address.h"
#include "physical_access.h"
#include "device_resource.h"

#include "device_abi.h"
#if NEVA_USB_SERVICE
#include "usb_service.h"
#endif
#include "debug.h"
#include "event.h"
#include "gic.h"
#include "handle.h"
#include "irq.h"
#include "mmu.h"
#include "panic.h"
#include "pmm.h"
#include "spinlock.h"
#include "user_access.h"
#include "vm.h"
#include "vm_failure.h"

#include <stddef.h>
#include <stdint.h>

extern void* kmalloc(size_t size);
extern void kfree(void* pointer);

#define VIRTIO_MMIO_FALLBACK_BASE 0x0A000000UL
#define VIRTIO_MMIO_STRIDE 0x200UL
#define VIRTIO_MMIO_RESOURCE_BYTES 0x200UL
#define VIRTIO_MMIO_MAGIC_VALUE 0x000U
#define VIRTIO_MMIO_VERSION 0x004U
#define VIRTIO_MMIO_DEVICE_ID 0x008U
#define VIRTIO_MMIO_VENDOR_ID 0x00CU
#define VIRTIO_MMIO_STATUS 0x070U
#define VIRTIO_MAGIC 0x74726976U
#define VIRTIO_DEVICE_NETWORK 1U
#define VIRTIO_DEVICE_BLOCK 2U
#define VIRTIO_DEVICE_GPU 16U
#define VIRTIO_DEVICE_INPUT 18U

#define DEVICE_MAPPING_MAX 8U
#define DEVICE_CATALOG_LIMIT 8U
#define DEVICE_DMA_BUFFER_LIMIT 64U

typedef struct NevaDeviceObject NevaDeviceObject;
typedef struct NevaDmaDomainObject NevaDmaDomainObject;
typedef struct NevaIrqObject NevaIrqObject;
typedef struct NevaIrqHandleObject NevaIrqHandleObject;

typedef struct {
    NevaObject base;
    SpinLock lock;
    NevaDeviceObject* devices[DEVICE_CATALOG_LIMIT];
    uint32_t generation;
    uint16_t device_count;
    uint16_t published_count;
} NevaDeviceCatalogObject;

struct NevaDeviceObject {
    NevaObject base;
    SpinLock lock;
    const PlatformDevice* platform;
    uintptr_t mmio_base;
    uint64_t device_id;
    uint32_t vendor_id;
    uint32_t transport_index;
    uint32_t virtio_device_id;
    uint32_t device_class;
    uint32_t reset_generation;
    NevaIrqObject* irq;
    uint8_t present;
    uint8_t usb;
};

static uint32_t virtio_device_class(uint32_t device_id) {
    if (device_id == VIRTIO_DEVICE_BLOCK) return NEVA_DEVICE_BLOCK;
    if (device_id == VIRTIO_DEVICE_NETWORK) return NEVA_DEVICE_NETWORK;
    if (device_id == VIRTIO_DEVICE_GPU) return NEVA_DEVICE_DISPLAY;
    if (device_id == VIRTIO_DEVICE_INPUT) return NEVA_DEVICE_INPUT;
    return NEVA_DEVICE_OTHER;
}

static const char* virtio_device_name(uint32_t device_id) {
    if (device_id == VIRTIO_DEVICE_BLOCK) return "virtio-blk";
    if (device_id == VIRTIO_DEVICE_NETWORK) return "virtio-net";
    if (device_id == VIRTIO_DEVICE_GPU) return "virtio-gpu";
    if (device_id == VIRTIO_DEVICE_INPUT) return "virtio-input";
    return "virtio-device";
}

struct NevaIrqObject {
    NevaObject base;
    SpinLock lock;
    NevaDeviceObject* device;
    NevaEvent* event;
    NevaObject* owner_domain;
    NevaEvent* retired_event;
    NevaObject* retired_domain;
    uint64_t observed_count;
    uint32_t intid;
    uint32_t generation;
    uint32_t reset_generation;
    uint32_t flags;
    uint8_t registered;
    uint8_t bound;
    uint8_t masked;
};

struct NevaIrqHandleObject {
    NevaObject base;
    NevaIrqObject* source;
    uint32_t reset_generation;
};

typedef struct {
    NevaObject base;
    NevaDeviceObject* device;
    uintptr_t physical_base;
    uint64_t resource_id;
    uint64_t byte_length;
    uint32_t page_offset;
    uint32_t flags;
    uint32_t mapping_generation;
    uint32_t reset_generation;
} NevaMmioObject;

struct NevaDmaDomainObject {
    NevaObject base;
    SpinLock lock;
    NevaDeviceObject* device;
    uint64_t domain_id;
    uint64_t maximum_bytes;
    uint64_t charged_bytes;
    uint32_t maximum_buffers;
    uint32_t buffer_count;
    uint32_t reset_generation;
};

typedef struct {
    NevaObject base;
    NevaDmaDomainObject* domain;
    uintptr_t physical_base;
    uint64_t buffer_id;
    uint64_t byte_length;
    uint64_t allocated_bytes;
    uint32_t flags;
    uint32_t sync_generation;
    int allocation_order;
} NevaDmaBufferObject;

static NevaDeviceCatalogObject g_catalog;
static NevaDeviceObject g_devices[DEVICE_CATALOG_LIMIT];
static NevaIrqObject g_irqs[DEVICE_CATALOG_LIMIT];
static SpinLock g_identity_lock;
static uint64_t g_next_domain_id = 1;
static uint64_t g_next_buffer_id = 1;

static uint64_t allocate_identity(uint64_t* next) {
    uint64_t irq_state = spinlock_acquire_irqsave(&g_identity_lock);
    uint64_t identity = (*next)++;
    if (identity == 0) identity = (*next)++;
    spinlock_release(&g_identity_lock);
    spinlock_irq_restore(irq_state);
    return identity;
}

static int device_generation_current(const NevaDeviceObject* device,
                                     uint32_t generation) {
    return device && device->present
        && generation == device->reset_generation;
}

static uint32_t mmio_read32(uintptr_t base, uint32_t offset) {
    return *(volatile uint32_t*)mmio_to_kernel(base + offset);
}

static void mmio_write32(uintptr_t base, uint32_t offset, uint32_t value) {
    *(volatile uint32_t*)mmio_to_kernel(base + offset) = value;
}

static int reset_transport(NevaDeviceObject* device) {
    if (device->platform) return device->platform->quiesce();
    mmio_write32(device->mmio_base, VIRTIO_MMIO_STATUS, 0);
    __asm__ volatile("dsb sy" ::: "memory");
    for (uint32_t spin = 0; spin < 1000000U; spin++) {
        if (mmio_read32(device->mmio_base, VIRTIO_MMIO_STATUS) == 0) {
            __asm__ volatile("dsb sy" ::: "memory");
            return 0;
        }
    }
    return -1;
}

static int exact_message(const NevaMessage* message, size_t size) {
    return message && message->arg1 == size;
}

static NevaStatus copy_request(const NevaMessage* message, void* request,
                               size_t size) {
    return exact_message(message, size)
            && copy_from_rpc(message, request, (uintptr_t)message->arg0, size) == 0
        ? NEVA_STATUS_OK : NEVA_STATUS_INVALID_ARGUMENT;
}

static NevaStatus copy_result(const NevaMessage* message, const void* result,
                              size_t size) {
    if (!exact_message(message, size)) return NEVA_STATUS_INVALID_ARGUMENT;
    return copy_to_rpc(message, (uintptr_t)message->arg0, result, size) == 0
        ? NEVA_STATUS_OK : NEVA_STATUS_FAULT;
}

static int reserve_mapping_slot(NevaThread* thread) {
    for (uint32_t i = 0; i < DEVICE_MAPPING_MAX; i++) {
        if (!thread->device_mappings[i].object) return (int)i;
    }
    return -1;
}

static uintptr_t map_resource(NevaThread* thread, NevaObject* object,
                              uint64_t owner_id, uintptr_t physical_base,
                              uint32_t page_count, uint64_t pte_flags,
                              VmProt protection) {
    if (!thread || !thread->address_space || !object || page_count == 0) return 0;
    int slot = reserve_mapping_slot(thread);
    if (slot < 0) return 0;
    AddressSpace* address_space = thread->address_space;
    if (vm_address_pin(&address_space->vm) != NEVA_STATUS_OK) return 0;
    uint64_t irq_state = vm_address_lock(&address_space->vm);
    uintptr_t length = (uintptr_t)page_count * PAGE_SIZE;
    uintptr_t virtual_address = 0;
    if (vm_area_select_free_range(&address_space->vm.areas,
                                  USER_SHM_BASE, USER_SHM_TOP, length,
                                  VM_SEARCH_BOTTOM_UP, &virtual_address)
            != NEVA_STATUS_OK) {
        vm_address_unlock(&address_space->vm, irq_state);
        vm_address_unpin(&address_space->vm);
        return 0;
    }
    NevaObject* retained = object_acquire(object);
    VmAreaSpec specification = {
        .start = virtual_address,
        .end = virtual_address + length,
        .prot = protection,
        .max_prot = protection,
        .map_flags = VM_MAP_SHARED | VM_MAP_DONTFORK,
        .attributes = VM_AREA_RESERVED,
        .kind = VM_AREA_DEVICE,
        .object = retained,
        .owner_id = owner_id,
    };
    if (!retained
        || vm_area_insert(&address_space->vm.areas, &specification)
               != NEVA_STATUS_OK) {
        object_release(retained);
        vm_address_unlock(&address_space->vm, irq_state);
        vm_address_unpin(&address_space->vm);
        return 0;
    }
    VmAreaRemoval rollback = { 0 };
    if (vm_area_remove_owned_prepare(
            &address_space->vm.areas, virtual_address,
            virtual_address + length, VM_AREA_DEVICE, owner_id,
            &rollback) != NEVA_STATUS_OK) {
        (void)vm_area_remove_owned(&address_space->vm.areas, virtual_address,
                                   virtual_address + length, VM_AREA_DEVICE,
                                   owner_id);
        object_release(retained);
        vm_address_unlock(&address_space->vm, irq_state);
        vm_address_unpin(&address_space->vm);
        return 0;
    }
    uint32_t mapped = 0;
    for (; mapped < page_count; mapped++) {
        if (mmu_map_page(address_space,
                         virtual_address + (uintptr_t)mapped * PAGE_SIZE,
                         physical_base + (uintptr_t)mapped * PAGE_SIZE,
                         pte_flags) != 0) {
            break;
        }
    }
    if (mapped != page_count) {
        for (uint32_t i = 0; i < mapped; i++) {
            (void)mmu_unmap_page(address_space,
                                 virtual_address + (uintptr_t)i * PAGE_SIZE);
        }
        mmu_prune_empty_user_tables(address_space, virtual_address,
                                    virtual_address + length);
        vm_area_remove_commit(&rollback);
        object_release(retained);
        vm_address_unlock(&address_space->vm, irq_state);
        vm_address_unpin(&address_space->vm);
        return 0;
    }
    vm_area_remove_cancel(&rollback);
    vm_address_unlock(&address_space->vm, irq_state);
    vm_address_unpin(&address_space->vm);
    thread->device_mappings[slot].object = retained;
    thread->device_mappings[slot].vaddr = virtual_address;
    thread->device_mappings[slot].page_count = page_count;
    thread->device_mappings[slot].owner_id = owner_id;
    return virtual_address;
}

static NevaStatus unmap_resource(NevaThread* thread, NevaObject* object) {
    if (!thread || !thread->address_space || !object) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    int slot = -1;
    for (uint32_t i = 0; i < DEVICE_MAPPING_MAX; i++) {
        if (thread->device_mappings[i].object == object) {
            slot = (int)i;
            break;
        }
    }
    if (slot < 0) return NEVA_STATUS_NOT_FOUND;
    AddressSpace* address_space = thread->address_space;
    if (vm_address_pin(&address_space->vm) != NEVA_STATUS_OK) {
        return NEVA_STATUS_BAD_STATE;
    }
    uint64_t irq_state = vm_address_lock(&address_space->vm);
    uintptr_t start = thread->device_mappings[slot].vaddr;
    uintptr_t end = start
        + (uintptr_t)thread->device_mappings[slot].page_count * PAGE_SIZE;
    VmAreaRemoval removal = { 0 };
    NevaStatus status = vm_area_remove_owned_prepare(
        &address_space->vm.areas, start, end, VM_AREA_DEVICE,
        thread->device_mappings[slot].owner_id, &removal);
    if (status == NEVA_STATUS_OK) {
        for (uint32_t i = 0; i < thread->device_mappings[slot].page_count; i++) {
            (void)mmu_unmap_page(address_space,
                                 start + (uintptr_t)i * PAGE_SIZE);
        }
        mmu_prune_empty_user_tables(address_space, start, end);
        vm_area_remove_commit(&removal);
    }
    vm_address_unlock(&address_space->vm, irq_state);
    vm_address_unpin(&address_space->vm);
    if (status != NEVA_STATUS_OK) return status;
    NevaObject* retained = thread->device_mappings[slot].object;
    thread->device_mappings[slot].object = NULL;
    thread->device_mappings[slot].vaddr = 0;
    thread->device_mappings[slot].page_count = 0;
    thread->device_mappings[slot].owner_id = 0;
    object_release(retained);
    return NEVA_STATUS_OK;
}

void device_resource_unmap_all(NevaThread* thread) {
    if (!thread) return;
    for (;;) {
        NevaObject* object = NULL;
        for (uint32_t i = 0; i < DEVICE_MAPPING_MAX; i++) {
            if (thread->device_mappings[i].object) {
                object = thread->device_mappings[i].object;
                break;
            }
        }
        if (!object || unmap_resource(thread, object) != NEVA_STATUS_OK) break;
    }
}

static void device_irq_handler(uint32_t intid, void* context) {
    NevaIrqObject* irq = (NevaIrqObject*)context;
    if (!irq || irq->intid != intid) return;
    NevaEvent* event = NULL;
    int mask = 0;
    uint64_t irq_state = spinlock_acquire_irqsave(&irq->lock);
    if (irq->bound
        && device_generation_current(irq->device, irq->reset_generation)) {
        irq->observed_count++;
        if (irq->observed_count == 0) irq->observed_count++;
        if ((irq->flags & NEVA_IRQ_FLAG_MASK_ON_DELIVERY) != 0) {
            irq->masked = 1;
            mask = 1;
        }
        event = irq->event
            ? (NevaEvent*)object_acquire(&irq->event->base) : NULL;
    }
    if (mask) gic_disable_spi(intid);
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
    for (uint32_t i = 0; i < g_catalog.device_count; i++) {
        NevaDeviceObject* device = g_catalog.devices[i];
        NevaIrqObject* irq = device->irq;
        if (!irq) continue;
        uint64_t device_state = spinlock_acquire_irqsave(&device->lock);
        spinlock_acquire(&irq->lock);
        // A replacement bind drains the prior deferred pair before it can own
        // this IRQ, so these slots are empty for the one current owner.
        if (irq->owner_domain == domain && !irq->retired_event
            && !irq->retired_domain) {
            // Driver death is a DMA ownership boundary. Quiesce the transport
            // before the reaper can release the domain's buffers or mappings.
            // Readback is the device-visible reset completion fence.
            if (reset_transport(device) < 0) {
                spinlock_release(&irq->lock);
                spinlock_release(&device->lock);
                spinlock_irq_restore(device_state);
                // Returning would let the process reaper release DMA pages
                // while the device may still access its old virtqueue.
                panic_now("device-reset-timeout");
            }
            device->reset_generation++;
            if (device->reset_generation == 0) device->reset_generation++;
            irq->retired_event = irq->event;
            irq->retired_domain = irq->owner_domain;
            irq->event = NULL;
            irq->owner_domain = NULL;
            irq->bound = 0;
            irq->masked = 1;
            irq->generation++;
            if (irq->generation == 0) irq->generation++;
            irq->reset_generation = device->reset_generation;
            gic_disable_spi(irq->intid);
        }
        spinlock_release(&irq->lock);
        spinlock_release(&device->lock);
        spinlock_irq_restore(device_state);
    }
}

void device_resource_domain_released(NevaObject* domain) {
    if (!domain) return;
    for (uint32_t i = 0; i < g_catalog.device_count; i++) {
        NevaIrqObject* irq = g_catalog.devices[i]->irq;
        if (!irq) continue;
        NevaEvent* retired_event = NULL;
        NevaObject* retired_domain = NULL;
        uint64_t irq_state = spinlock_acquire_irqsave(&irq->lock);
        if (irq->retired_domain == domain) {
            retired_event = irq->retired_event;
            retired_domain = irq->retired_domain;
            irq->retired_event = NULL;
            irq->retired_domain = NULL;
        }
        spinlock_release(&irq->lock);
        spinlock_irq_restore(irq_state);
        if (retired_event) object_release(&retired_event->base);
        object_release(retired_domain);
    }
}

static uint64_t irq_rpc(NevaObject* object, const NevaMessage* message) {
    NevaIrqHandleObject* handle = (NevaIrqHandleObject*)object;
    NevaIrqObject* irq = handle->source;
    if (!message || !message->caller) return NEVA_STATUS_INVALID_ARGUMENT;
    if (!device_generation_current(irq->device, handle->reset_generation)) {
        return NEVA_STATUS_STALE;
    }
    if (message->method == IRQ_RPC_QUERY) {
        NevaIrqInfoV1 info = {
            .magic = NEVA_IRQ_INFO_MAGIC,
            .version = NEVA_DEVICE_ABI_VERSION,
            .size = sizeof(info),
            .intid = irq->intid,
            .trigger = NEVA_IRQ_EDGE,
            .polarity = NEVA_IRQ_ACTIVE_HIGH,
            .generation = irq->generation,
            .flags = NEVA_IRQ_FLAG_MASK_ON_DELIVERY,
        };
        return copy_result(message, &info, sizeof(info));
    }
    if (message->method == IRQ_RPC_BIND_EVENT) {
        NevaIrqBindV1 request = { 0 };
        NevaStatus status = copy_request(message, &request, sizeof(request));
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
        NevaEvent* retired_event = NULL;
        NevaObject* retired_domain = NULL;
        uint64_t irq_state = spinlock_acquire_irqsave(&irq->lock);
        retired_event = irq->retired_event;
        retired_domain = irq->retired_domain;
        irq->retired_event = NULL;
        irq->retired_domain = NULL;
        if (irq->bound && irq->owner_domain != domain) {
            spinlock_release(&irq->lock);
            spinlock_irq_restore(irq_state);
            if (retired_event) object_release(&retired_event->base);
            object_release(retired_domain);
            object_release(event_object);
            return NEVA_STATUS_BUSY;
        }
        NevaEvent* old_event = irq->event;
        NevaObject* old_domain = irq->owner_domain;
        irq->owner_domain = object_acquire(domain);
        irq->event = (NevaEvent*)event_object;
        irq->flags = request.flags;
        irq->bound = 1;
        irq->masked = 0;
        irq->observed_count = 0;
        irq->generation++;
        if (irq->generation == 0) irq->generation++;
        uint32_t generation = irq->generation;
        // Publish hardware and ownership together; an old disable must never
        // run after a replacement provider has completed its new bind.
        if (irq->device->platform && irq->device->platform->level_irq)
            gic_enable_spi_level(irq->intid, 0xA0);
        else gic_enable_spi(irq->intid, 0xA0);
        spinlock_release(&irq->lock);
        spinlock_irq_restore(irq_state);
        if (retired_event) object_release(&retired_event->base);
        object_release(retired_domain);
        if (old_event) object_release(&old_event->base);
        object_release(old_domain);
        return generation;
    }
    if (message->method == IRQ_RPC_UNBIND
        || message->method == IRQ_RPC_MASK
        || message->method == IRQ_RPC_UNMASK) {
        NevaResourceGenerationV1 request = { 0 };
        NevaStatus status = copy_request(message, &request, sizeof(request));
        if (status != NEVA_STATUS_OK) return status;
        if (request.magic != NEVA_RESOURCE_GENERATION_MAGIC
            || request.version != NEVA_DEVICE_ABI_VERSION
            || request.size != sizeof(request) || request.flags != 0
            || request.reserved[0] != 0 || request.reserved[1] != 0
            || request.expected_generation != irq->generation) {
            return request.expected_generation != irq->generation
                ? NEVA_STATUS_STALE : NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaEvent* old_event = NULL;
        NevaObject* old_domain = NULL;
        uint64_t irq_state = spinlock_acquire_irqsave(&irq->lock);
        if (irq->owner_domain
            != (NevaObject*)message->caller->service_domain) {
            spinlock_release(&irq->lock);
            spinlock_irq_restore(irq_state);
            return NEVA_STATUS_ACCESS_DENIED;
        }
        if (message->method == IRQ_RPC_UNBIND) {
            old_event = irq->event;
            old_domain = irq->owner_domain;
            irq->event = NULL;
            irq->owner_domain = NULL;
            irq->bound = 0;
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
        if (irq->masked) gic_disable_spi(irq->intid);
        else gic_unmask_spi(irq->intid);
        spinlock_release(&irq->lock);
        spinlock_irq_restore(irq_state);
        if (old_event) object_release(&old_event->base);
        object_release(old_domain);
        return NEVA_STATUS_OK;
    }
    if (message->method == IRQ_RPC_COMPLETE) {
        NevaIrqCompleteV1 request = { 0 };
        NevaStatus status = copy_request(message, &request, sizeof(request));
        if (status != NEVA_STATUS_OK) return status;
        uint64_t irq_state = spinlock_acquire_irqsave(&irq->lock);
        int valid = request.magic == NEVA_IRQ_COMPLETE_MAGIC
            && request.version == NEVA_DEVICE_ABI_VERSION
            && request.size == sizeof(request) && request.reserved0 == 0
            && request.reserved1 == 0
            && request.expected_generation == irq->generation
            && request.observed_count == irq->observed_count
            && irq->bound && irq->masked
            && irq->owner_domain
                   == (NevaObject*)message->caller->service_domain;
        if (valid) {
            irq->masked = 0;
            gic_unmask_spi(irq->intid);
        }
        spinlock_release(&irq->lock);
        spinlock_irq_restore(irq_state);
        if (!valid) return NEVA_STATUS_STALE;
        return NEVA_STATUS_OK;
    }
    return NEVA_STATUS_NOT_SUPPORTED;
}

static void irq_handle_destroy(NevaObject* object) {
    NevaIrqHandleObject* handle = (NevaIrqHandleObject*)object;
    object_release(&handle->source->base);
    kfree(handle);
}

static const INevaObjectVTable irq_vtable = {
    .destroy = irq_handle_destroy,
    .get_type = NULL,
    .rpc = irq_rpc,
};

static const INevaObjectVTable irq_source_vtable = {
    .destroy = NULL,
    .get_type = NULL,
    .rpc = NULL,
};

static void mmio_destroy(NevaObject* object) {
    NevaMmioObject* region = (NevaMmioObject*)object;
    object_release(&region->device->base);
    kfree(region);
}

static void dma_domain_destroy(NevaObject* object) {
    NevaDmaDomainObject* domain = (NevaDmaDomainObject*)object;
    object_release(&domain->device->base);
    kfree(domain);
}

static void dma_buffer_destroy(NevaObject* object) {
    NevaDmaBufferObject* buffer = (NevaDmaBufferObject*)object;
    NevaDmaDomainObject* domain = buffer->domain;
    uint64_t irq_state = spinlock_acquire_irqsave(&domain->lock);
    if (domain->buffer_count > 0) domain->buffer_count--;
    if (buffer->allocated_bytes <= domain->charged_bytes) {
        domain->charged_bytes -= buffer->allocated_bytes;
    }
    spinlock_release(&domain->lock);
    spinlock_irq_restore(irq_state);
    pmm_free_pages(buffer->physical_base, buffer->allocation_order);
    object_release(&domain->base);
    kfree(buffer);
}

static uint64_t mmio_rpc(NevaObject* object, const NevaMessage* message) {
    NevaMmioObject* region = (NevaMmioObject*)object;
    if (!message || !message->caller) return NEVA_STATUS_INVALID_ARGUMENT;
    if (!device_generation_current(region->device,
                                   region->reset_generation)) {
        return NEVA_STATUS_STALE;
    }
    if (message->method == MMIO_RPC_QUERY) {
        NevaMmioInfoV1 info = {
            .magic = NEVA_MMIO_INFO_MAGIC,
            .version = NEVA_DEVICE_ABI_VERSION,
            .size = sizeof(info),
            .resource_id = region->resource_id,
            .byte_length = region->byte_length,
            .page_offset = region->page_offset,
            .flags = region->flags,
            .mapping_generation = region->mapping_generation,
        };
        return copy_result(message, &info, sizeof(info));
    }
    if (message->method == MMIO_RPC_MAP) {
        NevaMmioMapV1 request;
        NevaStatus status = copy_request(message, &request, sizeof(request));
        if (status != NEVA_STATUS_OK) return status;
        if (request.magic != NEVA_MMIO_MAP_MAGIC
            || request.version != NEVA_DEVICE_ABI_VERSION
            || request.size != sizeof(request) || request.reserved != 0
            || request.offset != 0 || request.length != region->byte_length
            || request.flags == 0
            || (request.flags & ~region->flags) != 0) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        if (reserve_mapping_slot(message->caller) < 0) {
            return NEVA_STATUS_LIMIT_REACHED;
        }
        // Supervisor-only leaf: EL0 accesses trap and are confined to the
        // exact sub-page resource by device_resource_handle_mmio_fault().
        uintptr_t mapped = map_resource(
            message->caller, object, region->resource_id,
            region->physical_base & ~(uintptr_t)(PAGE_SIZE - 1), 1,
            PTE_DEVICE | PTE_NG | PTE_BACKING_DEVICE,
            (request.flags & NEVA_MMIO_FLAG_WRITE)
                ? VM_PROT_READ | VM_PROT_WRITE : VM_PROT_READ);
        return mapped ? mapped + region->page_offset
                      : (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
    }
    if (message->method == MMIO_RPC_UNMAP) {
        NevaResourceGenerationV1 request;
        NevaStatus status = copy_request(message, &request, sizeof(request));
        if (status != NEVA_STATUS_OK) return status;
        if (request.magic != NEVA_RESOURCE_GENERATION_MAGIC
            || request.version != NEVA_DEVICE_ABI_VERSION
            || request.size != sizeof(request) || request.flags != 0
            || request.reserved[0] != 0 || request.reserved[1] != 0) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        if (request.expected_generation != region->mapping_generation) {
            return NEVA_STATUS_STALE;
        }
        status = unmap_resource(message->caller, object);
        if (status == NEVA_STATUS_OK) region->mapping_generation++;
        return status;
    }
    return NEVA_STATUS_NOT_SUPPORTED;
}

static uint64_t dma_buffer_rpc(NevaObject* object,
                               const NevaMessage* message) {
    NevaDmaBufferObject* buffer = (NevaDmaBufferObject*)object;
    if (!message || !message->caller) return NEVA_STATUS_INVALID_ARGUMENT;
    if (!device_generation_current(buffer->domain->device,
                                   buffer->domain->reset_generation)) {
        return NEVA_STATUS_STALE;
    }
    if (message->method == DMA_BUFFER_RPC_QUERY) {
        NevaDmaBufferInfoV1 info = {
            .magic = NEVA_DMA_BUFFER_MAGIC,
            .version = NEVA_DEVICE_ABI_VERSION,
            .size = sizeof(info),
            .buffer_id = buffer->buffer_id,
            .byte_length = buffer->byte_length,
            .device_address = buffer->physical_base,
            .flags = buffer->flags,
            .sync_generation = buffer->sync_generation,
        };
        return copy_result(message, &info, sizeof(info));
    }
    if (message->method == DMA_BUFFER_RPC_MAP_CPU) {
        if (message->arg0 != 0 || message->arg1 != 0) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        uint32_t page_count = (uint32_t)(buffer->allocated_bytes / PAGE_SIZE);
        uint64_t flags = PTE_VALID | PTE_AF | PTE_NG | PTE_USER
            | PTE_INNER_SH | PTE_ATTR_NORMAL_NC | PTE_PXN | PTE_UXN
            | PTE_BACKING_DEVICE;
        if ((buffer->flags & NEVA_DMA_FLAG_CPU_WRITE) == 0) flags |= PTE_RO;
        uintptr_t mapped = map_resource(
            message->caller, object, buffer->buffer_id,
            buffer->physical_base, page_count, flags,
            (buffer->flags & NEVA_DMA_FLAG_CPU_WRITE)
                ? VM_PROT_READ | VM_PROT_WRITE : VM_PROT_READ);
        return mapped ? mapped : (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
    }
    if (message->method == DMA_BUFFER_RPC_UNMAP_CPU) {
        NevaResourceGenerationV1 request;
        NevaStatus status = copy_request(message, &request, sizeof(request));
        if (status != NEVA_STATUS_OK) return status;
        if (request.magic != NEVA_RESOURCE_GENERATION_MAGIC
            || request.version != NEVA_DEVICE_ABI_VERSION
            || request.size != sizeof(request) || request.flags != 0
            || request.reserved[0] != 0 || request.reserved[1] != 0) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        if (request.expected_generation != buffer->sync_generation) {
            return NEVA_STATUS_STALE;
        }
        return unmap_resource(message->caller, object);
    }
    if (message->method == DMA_BUFFER_RPC_SYNC_FOR_DEVICE
        || message->method == DMA_BUFFER_RPC_SYNC_FOR_CPU) {
        NevaDmaSyncV1 request;
        NevaStatus status = copy_request(message, &request, sizeof(request));
        if (status != NEVA_STATUS_OK) return status;
        if (request.magic != NEVA_DMA_SYNC_MAGIC
            || request.version != NEVA_DEVICE_ABI_VERSION
            || request.size != sizeof(request)
            || request.expected_generation != buffer->sync_generation
            || request.flags != 0 || request.offset > buffer->byte_length
            || request.length > buffer->byte_length - request.offset) {
            return request.expected_generation != buffer->sync_generation
                ? NEVA_STATUS_STALE : NEVA_STATUS_INVALID_ARGUMENT;
        }
        __asm__ volatile("dsb sy" ::: "memory");
        buffer->sync_generation++;
        return NEVA_STATUS_OK;
    }
    return NEVA_STATUS_NOT_SUPPORTED;
}

static const INevaObjectVTable mmio_vtable = {
    .destroy = mmio_destroy,
    .get_type = NULL,
    .rpc = mmio_rpc,
};

static const INevaObjectVTable dma_buffer_vtable = {
    .destroy = dma_buffer_destroy,
    .get_type = NULL,
    .rpc = dma_buffer_rpc,
};

static uint64_t dma_domain_rpc(NevaObject* object,
                               const NevaMessage* message) {
    NevaDmaDomainObject* domain = (NevaDmaDomainObject*)object;
    if (!message || !message->caller) return NEVA_STATUS_INVALID_ARGUMENT;
    if (!device_generation_current(domain->device,
                                   domain->reset_generation)) {
        return NEVA_STATUS_STALE;
    }
    if (message->method == DMA_DOMAIN_RPC_QUERY) {
        NevaDmaDomainInfoV1 info;
        uint64_t irq_state = spinlock_acquire_irqsave(&domain->lock);
        info = (NevaDmaDomainInfoV1){
            .magic = NEVA_DMA_DOMAIN_MAGIC,
            .version = NEVA_DEVICE_ABI_VERSION,
            .size = sizeof(info),
            .domain_id = domain->domain_id,
            .mode = NEVA_DMA_BOUNCE,
            .flags = NEVA_DMA_FLAGS_MASK,
            .buffer_count = domain->buffer_count,
            .maximum_buffers = domain->maximum_buffers,
            .charged_bytes = domain->charged_bytes,
            .maximum_bytes = domain->maximum_bytes,
        };
        spinlock_release(&domain->lock);
        spinlock_irq_restore(irq_state);
        return copy_result(message, &info, sizeof(info));
    }
    if (message->method != DMA_DOMAIN_RPC_ALLOCATE) {
        return NEVA_STATUS_NOT_SUPPORTED;
    }
    NevaDmaAllocateV1 request;
    NevaStatus status = copy_request(message, &request, sizeof(request));
    if (status != NEVA_STATUS_OK) return status;
    if (request.magic != NEVA_DMA_ALLOC_MAGIC
        || request.version != NEVA_DEVICE_ABI_VERSION
        || request.size != sizeof(request) || request.reserved != 0
        || request.byte_length == 0
        || request.byte_length > NEVA_DMA_BUFFER_MAX_BYTES
        || request.alignment == 0
        || (request.alignment & (request.alignment - 1U)) != 0
        || request.alignment > request.byte_length
        || request.flags == 0
        || (request.flags & ~NEVA_DMA_FLAGS_MASK) != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint64_t pages = (request.byte_length + PAGE_SIZE - 1U) / PAGE_SIZE;
    int order = 0;
    while ((1ULL << order) < pages) order++;
    if (order > BUDDY_MAX_ORDER) return NEVA_STATUS_LIMIT_REACHED;
    uint64_t allocated_bytes = (1ULL << order) * PAGE_SIZE;
    uint64_t irq_state = spinlock_acquire_irqsave(&domain->lock);
    if (domain->reset_generation != domain->device->reset_generation) {
        status = NEVA_STATUS_STALE;
    } else if (domain->buffer_count >= domain->maximum_buffers
               || allocated_bytes > domain->maximum_bytes
                                      - domain->charged_bytes) {
        status = NEVA_STATUS_LIMIT_REACHED;
    } else {
        domain->buffer_count++;
        domain->charged_bytes += allocated_bytes;
        status = NEVA_STATUS_OK;
    }
    spinlock_release(&domain->lock);
    spinlock_irq_restore(irq_state);
    if (status != NEVA_STATUS_OK) return status;
    uintptr_t physical = pmm_alloc_pages(order);
    NevaDmaBufferObject* buffer = physical
        && !vm_failure_test_should_fail(VM_FAILURE_RESOURCE)
        ? (NevaDmaBufferObject*)kmalloc(sizeof(*buffer)) : NULL;
    if (!physical || !buffer) {
        if (physical) pmm_free_pages(physical, order);
        irq_state = spinlock_acquire_irqsave(&domain->lock);
        domain->buffer_count--;
        domain->charged_bytes -= allocated_bytes;
        spinlock_release(&domain->lock);
        spinlock_irq_restore(irq_state);
        return NEVA_STATUS_NO_MEMORY;
    }
    for (uint64_t i = 0; i < allocated_bytes; i++) {
        ((uint8_t*)physical_to_kernel(physical))[i] = 0;
    }
    object_init_typed(&buffer->base, &dma_buffer_vtable,
                      NEVA_OBJECT_DMA_BUFFER);
    buffer->domain = (NevaDmaDomainObject*)object_acquire(&domain->base);
    buffer->physical_base = physical;
    buffer->buffer_id = allocate_identity(&g_next_buffer_id);
    buffer->byte_length = request.byte_length;
    buffer->allocated_bytes = allocated_bytes;
    buffer->flags = request.flags;
    buffer->sync_generation = 1;
    buffer->allocation_order = order;
    neva_handle_t handle = vm_failure_test_should_fail(VM_FAILURE_RESOURCE)
        ? NEVA_INVALID_HANDLE : process_handle_register(
              message->caller, &buffer->base,
              HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC
                  | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_TRANSFER);
    if (!handle) {
        dma_buffer_destroy(&buffer->base);
        return (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
    }
    return handle;
}

static const INevaObjectVTable dma_domain_vtable = {
    .destroy = dma_domain_destroy,
    .get_type = NULL,
    .rpc = dma_domain_rpc,
};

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
    if (expected_generation != device->reset_generation) {
        spinlock_release(&device->lock);
        spinlock_irq_restore(irq_state);
        return NEVA_STATUS_STALE;
    }
    if (reset_transport(device) < 0) {
        spinlock_release(&device->lock);
        spinlock_irq_restore(irq_state);
        return NEVA_STATUS_IO;
    }
    device->reset_generation++;
    if (device->reset_generation == 0) device->reset_generation++;
    if (remove) device->present = 0;
    uint32_t generation = device->reset_generation;
    spinlock_release(&device->lock);
    spinlock_irq_restore(irq_state);

    NevaIrqObject* irq = device->irq;
    NevaEvent* old_event = NULL;
    NevaEvent* retired_event = NULL;
    NevaObject* old_domain = NULL;
    NevaObject* retired_domain = NULL;
    if (irq) {
        irq_state = spinlock_acquire_irqsave(&irq->lock);
        old_event = irq->event;
        old_domain = irq->owner_domain;
        retired_event = irq->retired_event;
        retired_domain = irq->retired_domain;
        irq->event = NULL;
        irq->owner_domain = NULL;
        irq->retired_event = NULL;
        irq->retired_domain = NULL;
        irq->bound = 0;
        irq->masked = 1;
        irq->generation++;
        if (irq->generation == 0) irq->generation++;
        irq->reset_generation = generation;
        gic_disable_spi(irq->intid);
        spinlock_release(&irq->lock);
        spinlock_irq_restore(irq_state);
    }
    if (old_event) object_release(&old_event->base);
    object_release(old_domain);
    if (retired_event) object_release(&retired_event->base);
    object_release(retired_domain);
    *generation_out = generation;
    return NEVA_STATUS_OK;
}

static uint64_t device_rpc(NevaObject* object, const NevaMessage* message) {
    NevaDeviceObject* device = (NevaDeviceObject*)object;
    if (!message || !message->caller) return NEVA_STATUS_INVALID_ARGUMENT;
    if (!device->present) return NEVA_STATUS_PEER_CLOSED;
    if (message->method == DEVICE_RPC_QUERY) {
        NevaDeviceInfoV1 info = {
            .magic = NEVA_DEVICE_INFO_MAGIC,
            .version = NEVA_DEVICE_ABI_VERSION,
            .size = sizeof(info),
            .device_id = device->device_id,
            .vendor_id = device->vendor_id,
            .device_class = device->device_class,
            .flags = device->usb ? 0 : NEVA_DEVICE_FLAG_RESETTABLE
                | (device->platform ? 0 : NEVA_DEVICE_FLAG_DMA_CAPABLE),
            .irq_count = device->usb ? 0 : 1,
            .mmio_count = device->usb ? 0 : 1,
            .dma_mode = device->platform || device->usb ? NEVA_DMA_NONE : NEVA_DMA_BOUNCE,
            .reset_generation = device->reset_generation,
        };
        return copy_result(message, &info, sizeof(info));
    }
    if (device->usb) {
#if NEVA_USB_SERVICE
        if (message->method == DEVICE_RPC_OPEN_USB) return usb_service_open(message);
#endif
        return NEVA_STATUS_NOT_SUPPORTED;
    }
    if (message->method == DEVICE_RPC_OPEN_MMIO) {
        NevaDeviceResourceOpenV1 request;
        NevaStatus status = copy_request(message, &request, sizeof(request));
        if (status != NEVA_STATUS_OK) return status;
        if (request.magic != NEVA_DEVICE_RESOURCE_OPEN_MAGIC
            || request.version != NEVA_DEVICE_ABI_VERSION
            || request.size != sizeof(request) || request.resource_index != 0
            || request.expected_reset_generation != device->reset_generation
            || request.flags != 0 || request.reserved != 0
            || (request.requested_rights
                & ~(HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
                    | HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT
                    | HANDLE_RIGHT_TRANSFER)) != 0) {
            return request.expected_reset_generation != device->reset_generation
                ? NEVA_STATUS_STALE : NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaMmioObject* region = vm_failure_test_should_fail(VM_FAILURE_RESOURCE)
            ? NULL : (NevaMmioObject*)kmalloc(sizeof(*region));
        if (!region) return NEVA_STATUS_NO_MEMORY;
        object_init_typed(&region->base, &mmio_vtable,
                          NEVA_OBJECT_MMIO_REGION);
        region->device = (NevaDeviceObject*)object_acquire(&device->base);
        region->physical_base = device->mmio_base;
        region->resource_id = (device->device_id << 8) | 1U;
        region->byte_length = device->platform ? device->platform->mmio_bytes
            : VIRTIO_MMIO_RESOURCE_BYTES;
        region->page_offset = (uint32_t)(device->mmio_base & (PAGE_SIZE - 1));
        region->flags = NEVA_MMIO_FLAGS_MASK;
        region->mapping_generation = 1;
        region->reset_generation = device->reset_generation;
        uint32_t rights = request.requested_rights;
        if ((rights & HANDLE_RIGHT_RPC) == 0) rights |= HANDLE_RIGHT_RPC;
        neva_handle_t handle = vm_failure_test_should_fail(VM_FAILURE_RESOURCE)
            ? NEVA_INVALID_HANDLE : process_handle_register(
                  message->caller, &region->base, rights);
        if (!handle) {
            mmio_destroy(&region->base);
            return (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
        }
        return handle;
    }
    if (message->method == DEVICE_RPC_OPEN_DMA_DOMAIN) {
        if (device->platform) return NEVA_STATUS_NOT_SUPPORTED;
        NevaDmaDomainCreateV1 request;
        NevaStatus status = copy_request(message, &request, sizeof(request));
        if (status != NEVA_STATUS_OK) return status;
        if (request.magic != NEVA_DMA_DOMAIN_CREATE_MAGIC
            || request.version != NEVA_DEVICE_ABI_VERSION
            || request.size != sizeof(request)
            || request.mode_ceiling < NEVA_DMA_BOUNCE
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
        object_init_typed(&domain->base, &dma_domain_vtable,
                          NEVA_OBJECT_DMA_DOMAIN);
        spinlock_init(&domain->lock);
        domain->device = (NevaDeviceObject*)object_acquire(&device->base);
        domain->domain_id = allocate_identity(&g_next_domain_id);
        domain->maximum_bytes = request.maximum_bytes;
        domain->charged_bytes = 0;
        domain->maximum_buffers = request.maximum_buffers;
        domain->buffer_count = 0;
        domain->reset_generation = device->reset_generation;
        neva_handle_t handle = vm_failure_test_should_fail(VM_FAILURE_RESOURCE)
            ? NEVA_INVALID_HANDLE : process_handle_register(
                  message->caller, &domain->base,
                  HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC
                      | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_ADMIN
                      | HANDLE_RIGHT_TRANSFER);
        if (!handle) {
            dma_domain_destroy(&domain->base);
            return (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
        }
        return handle;
    }
    if (message->method == DEVICE_RPC_RESET) {
        NevaDeviceResetV1 request;
        NevaStatus status = copy_request(message, &request, sizeof(request));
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
        return status == NEVA_STATUS_OK ? generation : (uint64_t)(int64_t)status;
    }
    if (message->method == DEVICE_RPC_REMOVE) {
        NevaDeviceRemoveV1 request;
        NevaStatus status = copy_request(message, &request, sizeof(request));
        if (status != NEVA_STATUS_OK) return status;
        if (request.magic != NEVA_DEVICE_REMOVE_MAGIC
            || request.version != NEVA_DEVICE_ABI_VERSION
            || request.size != sizeof(request) || request.flags != 0
            || request.reserved0 != 0 || request.reserved1 != 0) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        uint64_t catalog_state = spinlock_acquire_irqsave(&g_catalog.lock);
        if (request.expected_catalog_generation != g_catalog.generation) {
            spinlock_release(&g_catalog.lock);
            spinlock_irq_restore(catalog_state);
            return NEVA_STATUS_STALE;
        }
        uint32_t ignored_generation = 0;
        status = retire_device(device, request.expected_reset_generation,
                               1, &ignored_generation);
        if (status == NEVA_STATUS_OK) {
            if (g_catalog.published_count > 0) g_catalog.published_count--;
            g_catalog.generation++;
            if (g_catalog.generation == 0) g_catalog.generation++;
        }
        uint32_t catalog_generation = g_catalog.generation;
        spinlock_release(&g_catalog.lock);
        spinlock_irq_restore(catalog_state);
        return status == NEVA_STATUS_OK
            ? catalog_generation : (uint64_t)(int64_t)status;
    }
    if (message->method == DEVICE_RPC_OPEN_IRQ) {
        NevaDeviceResourceOpenV1 request = { 0 };
        NevaStatus status = copy_request(message, &request, sizeof(request));
        if (status != NEVA_STATUS_OK) return status;
        if (request.magic != NEVA_DEVICE_RESOURCE_OPEN_MAGIC
            || request.version != NEVA_DEVICE_ABI_VERSION
            || request.size != sizeof(request) || request.resource_index != 0
            || request.expected_reset_generation != device->reset_generation
            || request.flags != 0 || request.reserved != 0
            || request.requested_rights == 0
            || (request.requested_rights
                & ~(HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
                    | HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT
                    | HANDLE_RIGHT_ADMIN | HANDLE_RIGHT_TRANSFER)) != 0) {
            return request.expected_reset_generation != device->reset_generation
                ? NEVA_STATUS_STALE : NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaIrqObject* irq = device->irq;
        uint64_t irq_state = spinlock_acquire_irqsave(&irq->lock);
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
        object_init_typed(&capability->base, &irq_vtable, NEVA_OBJECT_IRQ);
        capability->source = (NevaIrqObject*)object_acquire(&irq->base);
        capability->reset_generation = device->reset_generation;
        neva_handle_t handle = vm_failure_test_should_fail(VM_FAILURE_RESOURCE)
            ? NEVA_INVALID_HANDLE : process_handle_register(
                  message->caller, &capability->base,
                  request.requested_rights);
        if (!handle) {
            irq_handle_destroy(&capability->base);
            return (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
        }
        return handle;
    }
    return NEVA_STATUS_NOT_SUPPORTED;
}

static const INevaObjectVTable device_vtable = {
    .destroy = NULL,
    .get_type = NULL,
    .rpc = device_rpc,
};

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

static uint64_t catalog_rpc(NevaObject* object, const NevaMessage* message) {
    NevaDeviceCatalogObject* catalog = (NevaDeviceCatalogObject*)object;
    if (!message || !message->caller) return NEVA_STATUS_INVALID_ARGUMENT;
    if (message->method == DEVICE_CATALOG_RPC_QUERY) {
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
        return copy_result(message, &info, sizeof(info));
    }
    if (message->method == DEVICE_CATALOG_RPC_LIST) {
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
        NevaDeviceCatalogEntryV1 entries[DEVICE_CATALOG_LIMIT] = { 0 };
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
        for (uint16_t i = 0; i < count; i++) {
            NevaDeviceObject* device = catalog_visible_device(
                catalog, (uint16_t)(request.start_index + i));
            if (!device) {
                spinlock_release(&catalog->lock);
                spinlock_irq_restore(catalog_state);
                return NEVA_STATUS_BAD_STATE;
            }
            const char* prefix = device->usb ? "rk3588-usb" : device->platform ? device->platform->name
                : virtio_device_name(device->virtio_device_id);
            uint32_t prefix_length = 0;
            while (prefix[prefix_length] != '\0'
                   && prefix_length < sizeof(entries[i].name) - 2U) {
                entries[i].name[prefix_length] = prefix[prefix_length];
                prefix_length++;
            }
            entries[i].name[prefix_length] =
                (char)('0' + device->transport_index % 10U);
            entries[i].device_id = device->device_id;
            entries[i].device_class = device->device_class;
            entries[i].flags = device->usb ? 0 : NEVA_DEVICE_FLAG_RESETTABLE
                | (device->platform ? 0 : NEVA_DEVICE_FLAG_DMA_CAPABLE);
            entries[i].irq_count = device->usb ? 0 : 1;
            entries[i].mmio_count = device->usb ? 0 : 1;
            entries[i].dma_mode = device->platform || device->usb ? NEVA_DMA_NONE : NEVA_DMA_BOUNCE;
        }
        request.entry_count = count;
        spinlock_release(&catalog->lock);
        spinlock_irq_restore(catalog_state);
        if (copy_to_rpc(message, (uintptr_t)message->arg0,
                        &request, sizeof(request)) < 0
            || copy_to_rpc(message,
                           (uintptr_t)message->arg0 + sizeof(request),
                           entries, (size_t)count * sizeof(entries[0])) < 0) {
            return NEVA_STATUS_FAULT;
        }
        return NEVA_STATUS_OK;
    }
    if (message->method == DEVICE_CATALOG_RPC_OPEN) {
        NevaDeviceCatalogOpenV1 request;
        NevaStatus status = copy_request(message, &request, sizeof(request));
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
    return NEVA_STATUS_NOT_SUPPORTED;
}

static const INevaObjectVTable catalog_vtable = {
    .destroy = NULL,
    .get_type = NULL,
    .rpc = catalog_rpc,
};

void device_resource_init_empty(void) {
    spinlock_init(&g_identity_lock);
    object_init_typed(&g_catalog.base, &catalog_vtable,
                      NEVA_OBJECT_DEVICE_CATALOG);
    spinlock_init(&g_catalog.lock);
    g_catalog.generation = 1;
    g_catalog.device_count = 0;
    g_catalog.published_count = 0;
    (void)object_acquire(&g_catalog.base); // Boot-lifetime catalog registry.
}

void device_resource_init(const DtbInfo* hardware) {
    device_resource_init_empty();
    uintptr_t base = hardware && hardware->virtio_mmio_base
        ? hardware->virtio_mmio_base : VIRTIO_MMIO_FALLBACK_BASE;
    uint32_t count = hardware && hardware->virtio_mmio_count
        ? hardware->virtio_mmio_count : 32U;
    if (count > 32U) count = 32U;
    for (uint32_t i = 0; i < count
                         && g_catalog.device_count < DEVICE_CATALOG_LIMIT; i++) {
        uintptr_t transport = base + (uintptr_t)i * VIRTIO_MMIO_STRIDE;
        uint32_t virtio_id = mmio_read32(transport, VIRTIO_MMIO_DEVICE_ID);
        uint32_t device_class = virtio_device_class(virtio_id);
        if (mmio_read32(transport, VIRTIO_MMIO_MAGIC_VALUE) != VIRTIO_MAGIC
            || device_class == NEVA_DEVICE_OTHER) {
            continue;
        }
        NevaDeviceObject* device = &g_devices[g_catalog.device_count];
        object_init_typed(&device->base, &device_vtable, NEVA_OBJECT_DEVICE);
        spinlock_init(&device->lock);
        device->mmio_base = transport;
        device->device_id = 0x5649525400000000ULL
            | ((uint64_t)virtio_id << 32) | ((uint64_t)i + 1U);
        device->vendor_id = mmio_read32(transport, VIRTIO_MMIO_VENDOR_ID);
        device->transport_index = i;
        device->virtio_device_id = virtio_id;
        device->device_class = device_class;
        LOG_INFO_U("device catalog: virtio id=", virtio_id);
        LOG_INFO_U("device catalog: transport=", i);
        device->reset_generation = 1;
        device->present = 1;
        NevaIrqObject* irq = &g_irqs[g_catalog.device_count];
        object_init_typed(&irq->base, &irq_source_vtable, NEVA_OBJECT_IRQ);
        spinlock_init(&irq->lock);
        irq->device = device;
        irq->intid = (hardware && hardware->virtio_spi_base
                          ? hardware->virtio_spi_base : 48U) + i;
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
        device->irq = irq;
        (void)object_acquire(&irq->base);
        g_catalog.devices[g_catalog.device_count++] =
            (NevaDeviceObject*)object_acquire(&device->base);
        g_catalog.published_count++;
    }
}

int device_resource_init_platform(const PlatformDevice* description) {
    device_resource_init_empty();
    if (!description) return 0;
    if (!description->quiesce || !description->access
        || !description->mmio_bytes || description->mmio_bytes > PAGE_SIZE
        || (description->mmio_base & (PAGE_SIZE - 1))
        || description->quiesce() < 0) return -1;
    NevaDeviceObject* device = &g_devices[0];
    object_init_typed(&device->base, &device_vtable, NEVA_OBJECT_DEVICE);
    spinlock_init(&device->lock);
    device->platform = description;
    device->mmio_base = description->mmio_base;
    device->device_id = description->device_id;
    device->vendor_id = description->vendor_id;
    device->device_class = description->device_class;
    device->reset_generation = 1;
    device->present = 1;
    NevaIrqObject* irq = &g_irqs[0];
    object_init_typed(&irq->base, &irq_source_vtable, NEVA_OBJECT_IRQ);
    spinlock_init(&irq->lock);
    irq->device = device;
    irq->intid = description->intid;
    irq->generation = irq->reset_generation = 1;
    irq->masked = 1;
    device->irq = irq;
    (void)object_acquire(&irq->base);
    g_catalog.devices[0] = (NevaDeviceObject*)object_acquire(&device->base);
    g_catalog.device_count = g_catalog.published_count = 1;
    return 0;
}

int device_resource_add_usb(void) {
    if (g_catalog.device_count >= DEVICE_CATALOG_LIMIT) return -1;
    NevaDeviceObject* device = &g_devices[g_catalog.device_count];
    object_init_typed(&device->base, &device_vtable, NEVA_OBJECT_DEVICE);
    spinlock_init(&device->lock);
    device->device_id = 0x524b555342000001ULL;
    device->vendor_id = 0x2207;
    device->device_class = NEVA_DEVICE_USB;
    device->reset_generation = 1;
    device->present = device->usb = 1;
    g_catalog.devices[g_catalog.device_count++] = (NevaDeviceObject*)object_acquire(&device->base);
    g_catalog.published_count++;
    return 0;
}

NevaObject* device_resource_catalog(void) {
    return &g_catalog.base;
}

int device_resource_handle_mmio_fault(NevaThread* thread, TrapFrame* frame,
                                      uintptr_t fault_address, uint64_t esr) {
    if (!thread || !thread->address_space || !frame) return 0;
    const VmArea* area = vm_area_find(
        &thread->address_space->vm.areas, fault_address);
    if (!area || area->kind != VM_AREA_DEVICE || !area->object) return 0;
    NevaObject* object = (NevaObject*)area->object;
    if (object->type != NEVA_OBJECT_MMIO_REGION) return 0;
    NevaMmioObject* region = (NevaMmioObject*)object;
    if (!device_generation_current(region->device,
                                   region->reset_generation)) {
        return 0;
    }
    uintptr_t resource_start = area->start + region->page_offset;
    if (fault_address < resource_start
        || fault_address >= resource_start + region->byte_length) {
        return 0;
    }
    uint32_t instruction = 0;
    if (copy_from_user(thread->address_space, &instruction,
                       (uintptr_t)frame->elr_el1, sizeof(instruction)) < 0) {
        return 0;
    }
    // AArch64 LDR/STR (unsigned immediate), restricted to naturally aligned
    // 32-bit accesses. Blockd uses explicit volatile uint32_t register access.
    if ((instruction & 0xFFC00000U) != 0xB9000000U
        && (instruction & 0xFFC00000U) != 0xB9400000U) {
        return 0;
    }
    uint32_t source_register = (instruction >> 5) & 31U;
    uint32_t target_register = instruction & 31U;
    uint32_t immediate = ((instruction >> 10) & 0xFFFU) * 4U;
    if (source_register == 31U) return 0;
    uintptr_t effective = (uintptr_t)frame->x[source_register] + immediate;
    if (effective != fault_address || (effective & 3U) != 0
        || effective > resource_start + region->byte_length - 4U) {
        return 0;
    }
    uint32_t offset = (uint32_t)(effective - resource_start);
    int write = (instruction & 0x00400000U) == 0;
    if (write) {
        if ((region->flags & NEVA_MMIO_FLAG_WRITE) == 0
            || (esr & (1ULL << 6)) == 0) {
            return 0;
        }
        uint32_t value = target_register == 31U ? 0U : (uint32_t)frame->x[target_register];
        if (region->device->platform) {
            if (region->device->platform->access(offset, 1, &value) < 0) return 0;
        } else mmio_write32(region->physical_base, offset, value);
    } else {
        if ((region->flags & NEVA_MMIO_FLAG_READ) == 0) return 0;
        uint32_t value;
        if (region->device->platform) {
            if (region->device->platform->access(offset, 0, &value) < 0) return 0;
        } else value = mmio_read32(region->physical_base, offset);
        if (target_register != 31U) frame->x[target_register] = value;
    }
    frame->elr_el1 += 4;
    return 1;
}
