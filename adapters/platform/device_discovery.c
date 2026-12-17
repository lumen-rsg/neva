#include "platform_device.h"
#include "arch_cpu.h"
#include "debug.h"
#include "device_abi.h"
#include "device_resource.h"
#include "dtb.h"
#include "kernel_address.h"
#include "kernel_platform.h"
#include "mmu.h"
#include "physical_access.h"

int platform_discover_pci_devices(const DtbInfo* hardware);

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
#define VIRTIO_DEVICE_SOUND 25U

typedef volatile uint32_t MmioReg32;

static uint32_t virtio_mmio_read32(uintptr_t base, uint32_t offset) {
    return *(MmioReg32*)mmio_to_kernel(base + offset);
}

static void virtio_mmio_write32(uintptr_t base, uint32_t offset, uint32_t value) {
    *(MmioReg32*)mmio_to_kernel(base + offset) = value;
}

static uint32_t virtio_device_class(uint32_t device_id) {
    if (device_id == VIRTIO_DEVICE_BLOCK) return NEVA_DEVICE_BLOCK;
    if (device_id == VIRTIO_DEVICE_NETWORK) return NEVA_DEVICE_NETWORK;
    if (device_id == VIRTIO_DEVICE_GPU) return NEVA_DEVICE_DISPLAY;
    if (device_id == VIRTIO_DEVICE_INPUT) return NEVA_DEVICE_INPUT;
    if (device_id == VIRTIO_DEVICE_SOUND) return NEVA_DEVICE_AUDIO;
    return NEVA_DEVICE_OTHER;
}

static const char* virtio_device_name(uint32_t device_id) {
    if (device_id == VIRTIO_DEVICE_BLOCK) return "virtio-blk";
    if (device_id == VIRTIO_DEVICE_NETWORK) return "virtio-net";
    if (device_id == VIRTIO_DEVICE_GPU) return "virtio-gpu";
    if (device_id == VIRTIO_DEVICE_INPUT) return "virtio-input";
    if (device_id == VIRTIO_DEVICE_SOUND) return "virtio-snd";
    return "virtio-device";
}

static int virtio_transport_quiesce(void* context) {
    uintptr_t mmio_base = (uintptr_t)context;
    virtio_mmio_write32(mmio_base, VIRTIO_MMIO_STATUS, 0);
    arch_memory_barrier_system();
    for (uint32_t spin = 0; spin < 1000000U; spin++) {
        if (virtio_mmio_read32(mmio_base, VIRTIO_MMIO_STATUS) == 0) {
            arch_memory_barrier_system();
            return 0;
        }
    }
    return -1;
}

static int virtio_transport_access(void* context, uint32_t offset,
                                   int write, uint32_t* value) {
    uintptr_t mmio_base = (uintptr_t)context;
    if (!value) return -1;
    if (write) virtio_mmio_write32(mmio_base, offset, *value);
    else *value = virtio_mmio_read32(mmio_base, offset);
    return 0;
}

static int platform_device_quiesce(void* context) {
    const PlatformDevice* device = (const PlatformDevice*)context;
    return (device && device->quiesce) ? device->quiesce() : -1;
}

static int platform_device_access(void* context, uint32_t offset,
                                  int write, uint32_t* value) {
    const PlatformDevice* device = (const PlatformDevice*)context;
    return (device && device->access) ? device->access(offset, write, value) : -1;
}

static int discover_platform_device(const PlatformDevice* description) {
    if (!description) return 0;
    if (!description->quiesce || !description->access
        || !description->mmio_bytes || description->mmio_bytes > MMU_PAGE_SIZE
        || (description->mmio_base & (MMU_PAGE_SIZE - 1))
        || description->quiesce() < 0) {
        return -1;
    }
    DeviceDescriptor desc = {
        .name = description->name,
        .instance_index = 0,
        .mmio_base = description->mmio_base,
        .mmio_bytes = description->mmio_bytes,
        .device_id = description->device_id,
        .vendor_id = description->vendor_id,
        .hardware_id = description->hardware_id,
        .device_class = description->device_class,
        .intid = description->intid,
        .dma_mode = NEVA_DMA_NONE,
        .flags = NEVA_DEVICE_FLAG_RESETTABLE,
        .has_irq = 1,
        .has_mmio = 1,
        .level_irq = (uint8_t)(description->level_irq != 0),
        .is_usb = 0,
        .transport_context = (void*)(uintptr_t)description,
        .quiesce = platform_device_quiesce,
        .access = platform_device_access,
    };
    return device_resource_register(&desc);
}

static int discover_virtio_devices(const DtbInfo* hardware) {
    uintptr_t base = hardware && hardware->virtio_mmio_base
        ? hardware->virtio_mmio_base : VIRTIO_MMIO_FALLBACK_BASE;
    uint32_t count = hardware && hardware->virtio_mmio_count
        ? hardware->virtio_mmio_count : 32U;
    if (count > 32U) count = 32U;

    for (uint32_t i = 0; i < count; i++) {
        uintptr_t transport = base + (uintptr_t)i * VIRTIO_MMIO_STRIDE;
        uint32_t virtio_id = virtio_mmio_read32(transport, VIRTIO_MMIO_DEVICE_ID);
        uint32_t device_class = virtio_device_class(virtio_id);
        if (virtio_mmio_read32(transport, VIRTIO_MMIO_MAGIC_VALUE) != VIRTIO_MAGIC
            || device_class == NEVA_DEVICE_OTHER) {
            continue;
        }
        LOG_INFO_U("device catalog: virtio id=", virtio_id);
        LOG_INFO_U("device catalog: transport=", i);

        DeviceDescriptor desc = {
            .name = virtio_device_name(virtio_id),
            .instance_index = i,
            .mmio_base = transport,
            .mmio_bytes = VIRTIO_MMIO_RESOURCE_BYTES,
            .device_id = 0x5649525400000000ULL
                | ((uint64_t)virtio_id << 32) | ((uint64_t)i + 1U),
            .vendor_id = virtio_mmio_read32(transport, VIRTIO_MMIO_VENDOR_ID),
            .hardware_id = NEVA_HARDWARE_ID(NEVA_BUS_VIRTIO_MMIO, virtio_id),
            .device_class = device_class,
            .intid = (hardware && hardware->virtio_spi_base
                          ? hardware->virtio_spi_base : 48U) + i,
            .dma_mode = NEVA_DMA_BOUNCE,
            .flags = NEVA_DEVICE_FLAG_RESETTABLE | NEVA_DEVICE_FLAG_DMA_CAPABLE,
            .has_irq = 1,
            .has_mmio = 1,
            .level_irq = 0,
            .is_usb = 0,
            .transport_context = (void*)transport,
            .quiesce = virtio_transport_quiesce,
            .access = virtio_transport_access,
        };
        if (device_resource_register(&desc) < 0) break;
    }
    return 0;
}

int platform_devices_discover(const DeviceInfo* info) {
    if (kernel_platform()->rk3588) {
        return discover_platform_device(kernel_platform_device());
    }
    const DtbInfo* hardware =
        (info && info->valid) ? (const DtbInfo*)info->platform_handle : NULL;
    if (discover_virtio_devices(hardware) < 0) return -1;
    return platform_discover_pci_devices(hardware);
}

int platform_devices_register_usb(void) {
    DeviceDescriptor desc = {
        .name = "rk3588-usb",
        .instance_index = 0,
        .mmio_base = 0,
        .mmio_bytes = 0,
        .device_id = 0x524b555342000001ULL,
        .vendor_id = 0x2207,
        .hardware_id = NEVA_HW_ID_RK3588_USB,
        .device_class = NEVA_DEVICE_USB,
        .intid = 0,
        .dma_mode = NEVA_DMA_NONE,
        .flags = 0,
        .has_irq = 0,
        .has_mmio = 0,
        .level_irq = 0,
        .is_usb = 1,
        .transport_context = NULL,
        .quiesce = NULL,
        .access = NULL,
    };
    return device_resource_register(&desc);
}
