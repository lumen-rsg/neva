#pragma once

#include "logical_device.h"
#include "neva_abi.h"

#include <stddef.h>
#include <stdint.h>

// Item B typed hardware-delegation ABI. These contracts expose authorized
// resources, never arbitrary physical-address construction.

#define NEVA_DEVICE_ABI_VERSION 1U

#define NEVA_DEVICE_CATALOG_MAGIC 0x3143444EU // "NDC1"
#define NEVA_DEVICE_INFO_MAGIC 0x3145444EU // "NDE1"
#define NEVA_DEVICE_CATALOG_LIST_MAGIC 0x314C444EU // "NDL1"
#define NEVA_DEVICE_CATALOG_OPEN_MAGIC 0x314F444EU // "NDO1"
#define NEVA_DEVICE_RESOURCE_OPEN_MAGIC 0x3152444EU // "NDR1"
#define NEVA_DEVICE_RESET_MAGIC 0x3158444EU // "NDX1"
#define NEVA_DEVICE_REMOVE_MAGIC 0x314D524EU // "NRM1"
#define NEVA_IRQ_INFO_MAGIC 0x3149514EU // "NQI1"
#define NEVA_IRQ_BIND_MAGIC 0x3142514EU // "NQB1"
#define NEVA_IRQ_COMPLETE_MAGIC 0x3143514EU // "NQC1"
#define NEVA_MMIO_INFO_MAGIC 0x31494D4EU // "NMI1"
#define NEVA_MMIO_MAP_MAGIC 0x314D4D4EU // "NMM1"
#define NEVA_DMA_DOMAIN_MAGIC 0x31444D4EU // "NMD1"
#define NEVA_DMA_DOMAIN_CREATE_MAGIC 0x31434D4EU // "NMC1"
#define NEVA_DMA_ALLOC_MAGIC 0x31414D4EU // "NMA1"
#define NEVA_DMA_BUFFER_MAGIC 0x31424D4EU // "NMB1"
#define NEVA_DMA_SYNC_MAGIC 0x31534D4EU // "NMS1"
#define NEVA_RESOURCE_GENERATION_MAGIC 0x3147524EU // "NRG1"

#define NEVA_DEVICE_CATALOG_MAX 64U
#define NEVA_DEVICE_IRQ_MAX 8U
#define NEVA_DEVICE_MMIO_MAX 8U
#define NEVA_DMA_DOMAIN_BUFFER_MAX 64U
#define NEVA_DMA_BUFFER_MAX_BYTES (4U * 1024U * 1024U)
#define NEVA_DMA_DOMAIN_MAX_BYTES (128U * 1024U * 1024U)

typedef enum {
    DEVICE_CATALOG_RPC_QUERY = 1,
    DEVICE_CATALOG_RPC_LIST = 2,
    DEVICE_CATALOG_RPC_OPEN = 3,
} DeviceCatalogRpc;

typedef enum {
    DEVICE_RPC_QUERY = 1,
    DEVICE_RPC_OPEN_IRQ = 2,
    DEVICE_RPC_OPEN_MMIO = 3,
    DEVICE_RPC_OPEN_DMA_DOMAIN = 4,
    DEVICE_RPC_RESET = 5,
    DEVICE_RPC_REMOVE = 6,
    DEVICE_RPC_OPEN_USB = 7,
} DeviceRpc;

typedef enum {
    IRQ_RPC_QUERY = 1,
    IRQ_RPC_BIND_EVENT = 2,
    IRQ_RPC_UNBIND = 3,
    IRQ_RPC_MASK = 4,
    IRQ_RPC_UNMASK = 5,
    IRQ_RPC_COMPLETE = 6,
} IrqRpc;

typedef enum {
    MMIO_RPC_QUERY = 1,
    MMIO_RPC_MAP = 2,
    MMIO_RPC_UNMAP = 3,
    MMIO_RPC_CREATE_VMO = 4,
} MmioRpc;

typedef enum {
    DMA_DOMAIN_RPC_QUERY = 1,
    DMA_DOMAIN_RPC_ALLOCATE = 2,
} DmaDomainRpc;

typedef enum {
    DMA_BUFFER_RPC_QUERY = 1,
    DMA_BUFFER_RPC_MAP_CPU = 2,
    DMA_BUFFER_RPC_UNMAP_CPU = 3,
    DMA_BUFFER_RPC_SYNC_FOR_DEVICE = 4,
    DMA_BUFFER_RPC_SYNC_FOR_CPU = 5,
} DmaBufferRpc;

typedef enum {
    NEVA_BUS_UNKNOWN = 0,
    NEVA_BUS_PLATFORM = 1,
    NEVA_BUS_VIRTIO_MMIO = 2,
    NEVA_BUS_PCI = 3,
    NEVA_BUS_USB = 4,
    NEVA_BUS_VIRTUAL = 5,
} NevaHardwareBus;

#define NEVA_HARDWARE_ID(bus, device_code) \
    ((((uint32_t)(bus) & 0xFFU) << 24) \
     | ((uint32_t)(device_code) & 0x00FFFFFFU))
#define NEVA_HARDWARE_BUS(hardware_id) (((uint32_t)(hardware_id) >> 24) & 0xFFU)
#define NEVA_HARDWARE_CODE(hardware_id) ((uint32_t)(hardware_id) & 0x00FFFFFFU)
#define NEVA_MATCH_ANY_VENDOR 0xFFFFFFFFU
#define NEVA_MATCH_ANY_HARDWARE 0xFFFFFFFFU

#define NEVA_HW_ID_VIRTIO_NET NEVA_HARDWARE_ID(NEVA_BUS_VIRTIO_MMIO, 1U)
#define NEVA_HW_ID_VIRTIO_BLK NEVA_HARDWARE_ID(NEVA_BUS_VIRTIO_MMIO, 2U)
#define NEVA_HW_ID_VIRTIO_GPU NEVA_HARDWARE_ID(NEVA_BUS_VIRTIO_MMIO, 16U)
#define NEVA_HW_ID_VIRTIO_INPUT NEVA_HARDWARE_ID(NEVA_BUS_VIRTIO_MMIO, 18U)
#define NEVA_HW_ID_VIRTIO_SND NEVA_HARDWARE_ID(NEVA_BUS_VIRTIO_MMIO, 25U)
#define NEVA_HW_ID_VIRTIO_GPU_PCI NEVA_HARDWARE_ID(NEVA_BUS_PCI, 0x1050U)
#define NEVA_HW_ID_VIRTIO_SND_PCI NEVA_HARDWARE_ID(NEVA_BUS_PCI, 0x1059U)
#define NEVA_HW_ID_RK3588_SDMMC NEVA_HARDWARE_ID(NEVA_BUS_PLATFORM, 0x0001U)
#define NEVA_HW_ID_RK3588_USB NEVA_HARDWARE_ID(NEVA_BUS_PLATFORM, 0x0002U)
#define NEVA_HW_ID_RAM_DISK NEVA_HARDWARE_ID(NEVA_BUS_VIRTUAL, 0x0001U)

typedef enum {
    NEVA_IRQ_EDGE = 1,
    NEVA_IRQ_LEVEL = 2,
} NevaIrqTrigger;

typedef enum {
    NEVA_IRQ_ACTIVE_HIGH = 1,
    NEVA_IRQ_ACTIVE_LOW = 2,
} NevaIrqPolarity;

typedef enum {
    NEVA_DMA_NONE = 0,
    NEVA_DMA_BOUNCE = 1,
    NEVA_DMA_IOMMU = 2,
} NevaDmaMode;

#define NEVA_DEVICE_FLAG_RESETTABLE (1U << 0)
#define NEVA_DEVICE_FLAG_DMA_CAPABLE (1U << 1)
#define NEVA_DEVICE_FLAGS_MASK \
    (NEVA_DEVICE_FLAG_RESETTABLE | NEVA_DEVICE_FLAG_DMA_CAPABLE)

#define NEVA_IRQ_FLAG_MASK_ON_DELIVERY (1U << 0)
#define NEVA_IRQ_FLAGS_MASK NEVA_IRQ_FLAG_MASK_ON_DELIVERY

#define NEVA_MMIO_FLAG_READ (1U << 0)
#define NEVA_MMIO_FLAG_WRITE (1U << 1)
#define NEVA_MMIO_FLAG_DIRECT (1U << 2)
#define NEVA_MMIO_FLAG_PREFETCHABLE (1U << 3)
#define NEVA_MMIO_FLAGS_MASK (NEVA_MMIO_FLAG_READ | NEVA_MMIO_FLAG_WRITE)
#define NEVA_MMIO_INFO_FLAGS_MASK \
    (NEVA_MMIO_FLAG_READ | NEVA_MMIO_FLAG_WRITE \
     | NEVA_MMIO_FLAG_DIRECT | NEVA_MMIO_FLAG_PREFETCHABLE)

#define NEVA_DMA_FLAG_CPU_READ (1U << 0)
#define NEVA_DMA_FLAG_CPU_WRITE (1U << 1)
#define NEVA_DMA_FLAG_DEVICE_READ (1U << 2)
#define NEVA_DMA_FLAG_DEVICE_WRITE (1U << 3)
#define NEVA_DMA_FLAG_COHERENT (1U << 4)
#define NEVA_DMA_FLAGS_MASK \
    (NEVA_DMA_FLAG_CPU_READ | NEVA_DMA_FLAG_CPU_WRITE \
     | NEVA_DMA_FLAG_DEVICE_READ | NEVA_DMA_FLAG_DEVICE_WRITE)
#define NEVA_DMA_INFO_FLAGS_MASK \
    (NEVA_DMA_FLAGS_MASK | NEVA_DMA_FLAG_COHERENT)

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t generation;
    uint16_t device_count;
    uint16_t maximum_devices;
    uint32_t flags;
    uint32_t reserved0;
    uint64_t reserved1;
} NevaDeviceCatalogInfoV1;

// In/out header followed by entry_capacity NevaDeviceCatalogEntryV1 records.
// On success entry_count is the number written; if capacity is insufficient,
// the call fails without partial output and reports the required entry_count.
typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t expected_generation;
    uint16_t start_index;
    uint16_t entry_capacity;
    uint16_t entry_count;
    uint16_t reserved0;
    uint32_t flags;
    uint64_t reserved1;
} NevaDeviceCatalogListV1;

typedef struct {
    char name[32];
    uint64_t device_id;
    uint32_t device_class;
    uint32_t flags;
    uint16_t irq_count;
    uint16_t mmio_count;
    uint32_t dma_mode;
    uint32_t vendor_id;
    uint32_t hardware_id;
} NevaDeviceCatalogEntryV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint64_t expected_device_id;
    uint32_t expected_generation;
    uint16_t entry_index;
    uint16_t requested_rights;
    uint32_t flags;
    uint32_t reserved;
} NevaDeviceCatalogOpenV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint64_t device_id;
    uint32_t vendor_id;
    uint32_t device_class;
    uint32_t flags;
    uint32_t irq_count;
    uint32_t mmio_count;
    uint32_t dma_mode;
    uint32_t reset_generation;
    uint32_t hardware_id;
    uint64_t reserved[2];
} NevaDeviceInfoV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t resource_index;
    uint32_t expected_reset_generation;
    uint32_t requested_rights;
    uint32_t flags;
    uint64_t reserved;
} NevaDeviceResourceOpenV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t expected_reset_generation;
    uint32_t flags;
    uint64_t reserved[2];
} NevaDeviceResetV1;

// Permanently withdraws one discovered device from this boot's catalog. The
// platform object is not reusable until a future hotplug publication creates a
// new identity and generation.
typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t expected_reset_generation;
    uint32_t expected_catalog_generation;
    uint32_t flags;
    uint32_t reserved0;
    uint64_t reserved1;
} NevaDeviceRemoveV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t intid;
    uint32_t trigger;
    uint32_t polarity;
    uint32_t generation;
    uint32_t flags;
    uint32_t reserved;
} NevaIrqInfoV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t event_handle;
    uint32_t expected_generation;
    uint32_t flags;
    uint32_t reserved0;
    uint64_t reserved1;
} NevaIrqBindV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t expected_generation;
    uint32_t reserved0;
    uint64_t observed_count;
    uint64_t reserved1;
} NevaIrqCompleteV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint64_t resource_id;
    uint64_t byte_length;
    uint32_t page_offset;
    uint32_t flags;
    uint32_t mapping_generation;
    uint32_t reserved0;
    uint64_t reserved1;
} NevaMmioInfoV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint64_t offset;
    uint64_t length;
    uint32_t flags;
    uint32_t reserved;
} NevaMmioMapV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint64_t domain_id;
    uint32_t mode;
    uint32_t flags;
    uint32_t buffer_count;
    uint32_t maximum_buffers;
    uint64_t charged_bytes;
    uint64_t maximum_bytes;
} NevaDmaDomainInfoV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t mode_ceiling;
    uint32_t maximum_buffers;
    uint64_t maximum_bytes;
    uint32_t flags;
    uint32_t reserved;
} NevaDmaDomainCreateV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint64_t byte_length;
    uint32_t alignment;
    uint32_t flags;
    uint64_t reserved;
} NevaDmaAllocateV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint64_t buffer_id;
    uint64_t byte_length;
    uint64_t device_address;
    uint32_t flags;
    uint32_t sync_generation;
    uint64_t reserved;
} NevaDmaBufferInfoV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint64_t offset;
    uint64_t length;
    uint32_t expected_generation;
    uint32_t flags;
} NevaDmaSyncV1;

// Used by generation-guarded methods with no other input, including IRQ
// unbind/mask/unmask and MMIO/DMA CPU unmap.
typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t expected_generation;
    uint32_t flags;
    uint64_t reserved[2];
} NevaResourceGenerationV1;

_Static_assert(sizeof(NevaDeviceCatalogInfoV1) == 32,
               "NevaDeviceCatalogInfoV1 layout changed");
_Static_assert(sizeof(NevaDeviceCatalogListV1) == 32,
               "NevaDeviceCatalogListV1 layout changed");
_Static_assert(sizeof(NevaDeviceCatalogEntryV1) == 64,
               "NevaDeviceCatalogEntryV1 layout changed");
_Static_assert(sizeof(NevaDeviceCatalogOpenV1) == 32,
               "NevaDeviceCatalogOpenV1 layout changed");
_Static_assert(sizeof(NevaDeviceInfoV1) == 64,
               "NevaDeviceInfoV1 layout changed");
_Static_assert(sizeof(NevaDeviceResourceOpenV1) == 32,
               "NevaDeviceResourceOpenV1 layout changed");
_Static_assert(sizeof(NevaDeviceResetV1) == 32,
               "NevaDeviceResetV1 layout changed");
_Static_assert(sizeof(NevaDeviceRemoveV1) == 32,
               "NevaDeviceRemoveV1 layout changed");
_Static_assert(sizeof(NevaIrqInfoV1) == 32,
               "NevaIrqInfoV1 layout changed");
_Static_assert(sizeof(NevaIrqBindV1) == 32,
               "NevaIrqBindV1 layout changed");
_Static_assert(sizeof(NevaIrqCompleteV1) == 32,
               "NevaIrqCompleteV1 layout changed");
_Static_assert(sizeof(NevaMmioInfoV1) == 48,
               "NevaMmioInfoV1 layout changed");
_Static_assert(sizeof(NevaMmioMapV1) == 32,
               "NevaMmioMapV1 layout changed");
_Static_assert(sizeof(NevaDmaDomainInfoV1) == 48,
               "NevaDmaDomainInfoV1 layout changed");
_Static_assert(sizeof(NevaDmaDomainCreateV1) == 32,
               "NevaDmaDomainCreateV1 layout changed");
_Static_assert(sizeof(NevaDmaAllocateV1) == 32,
               "NevaDmaAllocateV1 layout changed");
_Static_assert(sizeof(NevaDmaBufferInfoV1) == 48,
               "NevaDmaBufferInfoV1 layout changed");
_Static_assert(sizeof(NevaDmaSyncV1) == 32,
               "NevaDmaSyncV1 layout changed");
_Static_assert(sizeof(NevaResourceGenerationV1) == 32,
               "NevaResourceGenerationV1 layout changed");
