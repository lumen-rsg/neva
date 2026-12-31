#include "libneva.h"

#include "device_abi.h"
#include "net_port/net_port.h"

#ifndef NEVA_DMA_FLAG_COHERENT
#define NEVA_DMA_FLAG_COHERENT (1U << 4)
#endif
#ifndef NEVA_HW_ID_VIRTIO_NET_PCI
#define NEVA_HW_ID_VIRTIO_NET_PCI NEVA_HARDWARE_ID(NEVA_BUS_PCI, 0x1041U)
#endif

#define VIRTIO_MAGIC 0x74726976U
#define VIRTIO_DEVICE_NETWORK 1U
#define VIRTIO_STATUS_ACKNOWLEDGE 1U
#define VIRTIO_STATUS_DRIVER 2U
#define VIRTIO_STATUS_DRIVER_OK 4U
#define VIRTIO_STATUS_FEATURES_OK 8U
#define VIRTIO_STATUS_FAILED 128U
#define VIRTIO_F_VERSION_1 (1ULL << 32)
#define VIRTIO_NET_F_MAC (1ULL << 5)
#define VIRTIO_NET_F_STATUS (1ULL << 16)

#define VIRTIO_PCI_CAP_COMMON_CFG 1U
#define VIRTIO_PCI_CAP_NOTIFY_CFG 2U
#define VIRTIO_PCI_CAP_ISR_CFG    3U
#define VIRTIO_PCI_CAP_DEVICE_CFG 4U

#define VIRTIO_MMIO_MAGIC_VALUE 0x000U
#define VIRTIO_MMIO_VERSION 0x004U
#define VIRTIO_MMIO_DEVICE_ID 0x008U
#define VIRTIO_MMIO_DEVICE_FEATURES 0x010U
#define VIRTIO_MMIO_DEVICE_FEATURES_SEL 0x014U
#define VIRTIO_MMIO_DRIVER_FEATURES 0x020U
#define VIRTIO_MMIO_DRIVER_FEATURES_SEL 0x024U
#define VIRTIO_MMIO_GUEST_PAGE_SIZE 0x028U
#define VIRTIO_MMIO_QUEUE_SEL 0x030U
#define VIRTIO_MMIO_QUEUE_NUM_MAX 0x034U
#define VIRTIO_MMIO_QUEUE_NUM 0x038U
#define VIRTIO_MMIO_QUEUE_ALIGN 0x03CU
#define VIRTIO_MMIO_QUEUE_PFN 0x040U
#define VIRTIO_MMIO_QUEUE_READY 0x044U
#define VIRTIO_MMIO_QUEUE_NOTIFY 0x050U
#define VIRTIO_MMIO_INTERRUPT_STATUS 0x060U
#define VIRTIO_MMIO_INTERRUPT_ACK 0x064U
#define VIRTIO_MMIO_STATUS 0x070U
#define VIRTIO_MMIO_QUEUE_DESC_LOW 0x080U
#define VIRTIO_MMIO_QUEUE_DESC_HIGH 0x084U
#define VIRTIO_MMIO_QUEUE_AVAIL_LOW 0x090U
#define VIRTIO_MMIO_QUEUE_AVAIL_HIGH 0x094U
#define VIRTIO_MMIO_QUEUE_USED_LOW 0x0A0U
#define VIRTIO_MMIO_QUEUE_USED_HIGH 0x0A4U
#define VIRTIO_MMIO_CONFIG 0x100U

#define VRING_DESC_F_NEXT 1U
#define VRING_DESC_F_WRITE 2U
#define VRING_AVAIL_F_NO_INTERRUPT 1U
#define VNET_QUEUE_SIZE 64U
#define VNET_TX_SLOTS 16U
#define VNET_TX_SLOT_BYTES 1600U
#define VNET_RX_DESC_OFFSET 0U
#define VNET_RX_AVAIL_OFFSET 1024U
#define VNET_RX_USED_OFFSET 4096U
#define VNET_TX_DESC_OFFSET 8192U
#define VNET_TX_AVAIL_OFFSET 9216U
#define VNET_TX_USED_OFFSET 12288U
#define VNET_TX_DATA_OFFSET 16384U
#define VNET_RX_DATA_OFFSET (VNET_TX_DATA_OFFSET + VNET_TX_SLOTS * VNET_TX_SLOT_BYTES)
#define VNET_RX_SLOT_BYTES 1536U
// Rounded up to a power-of-two page count (64 pages = 256 KiB) to match the
// kernel buddy DMA allocator so allocated_bytes fits within create.maximum_bytes.
#define VNET_DMA_BYTES 262144U
#define VNET_HEADER_LEGACY_BYTES 10U
#define VNET_HEADER_MODERN_BYTES 12U

typedef struct {
    uint32_t device_feature_select;
    uint32_t device_feature;
    uint32_t driver_feature_select;
    uint32_t driver_feature;
    uint16_t msix_config;
    uint16_t num_queues;
    uint8_t  device_status;
    uint8_t  config_generation;
    uint16_t queue_select;
    uint16_t queue_size;
    uint16_t queue_msix_vector;
    uint16_t queue_enable;
    uint16_t queue_notify_off;
    uint32_t queue_desc_lo;
    uint32_t queue_desc_hi;
    uint32_t queue_avail_lo;
    uint32_t queue_avail_hi;
    uint32_t queue_used_lo;
    uint32_t queue_used_hi;
} VirtioPciCommonCfg;

typedef struct {
    uint64_t address;
    uint32_t length;
    uint16_t flags;
    uint16_t next;
} VringDescriptor;

typedef struct {
    uint16_t flags;
    uint16_t index;
    uint16_t ring[VNET_QUEUE_SIZE];
    uint16_t used_event;
} VringAvailable;

typedef struct {
    uint32_t id;
    uint32_t length;
} VringUsedElement;

typedef struct {
    uint16_t flags;
    uint16_t index;
    VringUsedElement ring[VNET_QUEUE_SIZE];
    uint16_t available_event;
} VringUsed;

typedef struct {
    volatile uint32_t* registers;
    uint8_t is_pci;
    volatile uint8_t* pci_bar0;
    size_t pci_bar0_bytes;
    uint32_t pci_cfg_handle;
    const volatile uint8_t* pci_cfg;
    volatile VirtioPciCommonCfg* pci_common;
    volatile uint8_t* pci_notify_base;
    uint32_t pci_notify_bytes;
    uint32_t pci_notify_off_mult;
    uint16_t pci_queue_notify_off[2];
    const volatile uint8_t* pci_isr;
    volatile uint8_t* pci_device_cfg;
    uint32_t pci_device_cfg_bytes;

    uint8_t* dma;
    uint64_t dma_address;
    uint32_t dma_handle;
    uint32_t dma_sync_generation;
    uint8_t dma_coherent;
    uint32_t device_handle;
    uint32_t irq_handle;
    uint32_t irq_event;
    uint32_t irq_generation;
    uint32_t reset_generation;
    uint32_t version;
    uint16_t rx_used;
    uint16_t rx_used_cached;
    uint16_t rx_available;
    uint8_t rx_reposted;
    uint16_t tx_available;
    uint16_t tx_used;
    uint32_t tx_slot_in_use;
    uint8_t tx_pending_notify;
    uint64_t irq_count;
    uint32_t client_event;
    uint32_t wake_event;
    uint32_t irq_pending;
    int irq_thread_started;
    uint8_t mac[6];
    uint8_t link_up;
} VirtioNetDevice;

static VirtioNetDevice g_dev;
static uint8_t g_irq_stack[16384] __attribute__((aligned(16)));

static uint32_t startup_handle(const char* name, uint32_t type) {
    NevaStartupHandleV1 record;
    if (neva_startup_find(name, &record) != NEVA_STATUS_OK
        || (type != 0 && record.object_type != type)) {
        return NEVA_INVALID_HANDLE;
    }
    return record.handle;
}

static int fail_stage(const char* stage) {
    neva_log_kv(NEVA_LOG_ERR, "DRV_VIRTIO_NET: stage=", stage);
    return -1;
}

static uint32_t reg_read(const VirtioNetDevice* dev, uint32_t offset) {
    return dev->registers[offset / sizeof(uint32_t)];
}

static void reg_write(VirtioNetDevice* dev, uint32_t offset, uint32_t value) {
    dev->registers[offset / sizeof(uint32_t)] = value;
}

static uint32_t pci_cfg_read32(const volatile uint8_t* base, uint32_t offset) {
    uint32_t b0 = (uint32_t)base[offset + 0U];
    uint32_t b1 = (uint32_t)base[offset + 1U];
    uint32_t b2 = (uint32_t)base[offset + 2U];
    uint32_t b3 = (uint32_t)base[offset + 3U];
    return b0 | (b1 << 8) | (b2 << 16) | (b3 << 24);
}

static uint32_t transport_net_cfg_read32(const VirtioNetDevice* dev,
                                         uint32_t cfg_offset) {
    if (dev->is_pci) {
        if (cfg_offset + 4U > dev->pci_device_cfg_bytes) return 0U;
        return *(const volatile uint32_t*)(dev->pci_device_cfg + cfg_offset);
    }
    return reg_read(dev, VIRTIO_MMIO_CONFIG + cfg_offset);
}

static void transport_notify_queue(VirtioNetDevice* dev, uint32_t queue_index) {
    if (dev->is_pci) {
        if (queue_index >= 2U) return;
        uint32_t off = (uint32_t)dev->pci_queue_notify_off[queue_index]
            * dev->pci_notify_off_mult;
        if (off + sizeof(uint16_t) <= dev->pci_notify_bytes) {
            *(volatile uint16_t*)(dev->pci_notify_base + off) =
                (uint16_t)queue_index;
            neva_memory_barrier();
        }
    } else {
        reg_write(dev, VIRTIO_MMIO_QUEUE_NOTIFY, queue_index);
    }
}

static uint32_t transport_read_ack_isr(VirtioNetDevice* dev) {
    if (dev->is_pci) {
        return (uint32_t)(*dev->pci_isr);
    }
    uint32_t status = reg_read(dev, VIRTIO_MMIO_INTERRUPT_STATUS);
    if (status) reg_write(dev, VIRTIO_MMIO_INTERRUPT_ACK, status);
    return status;
}

static uint8_t transport_get_status(const VirtioNetDevice* dev) {
    if (dev->is_pci) {
        return dev->pci_common->device_status;
    }
    return (uint8_t)reg_read(dev, VIRTIO_MMIO_STATUS);
}

static void transport_set_status(VirtioNetDevice* dev, uint8_t status) {
    if (dev->is_pci) {
        dev->pci_common->device_status = status;
        neva_memory_barrier();
        (void)dev->pci_common->device_status;
    } else {
        reg_write(dev, VIRTIO_MMIO_STATUS, status);
    }
}

static uint32_t virtio_net_header_bytes(const VirtioNetDevice* dev) {
    return dev->version == 2U ? VNET_HEADER_MODERN_BYTES
                              : VNET_HEADER_LEGACY_BYTES;
}

static int open_and_map_mmio(VirtioNetDevice* dev, uint32_t index,
                             uint32_t open_rights, uint32_t map_flags,
                             size_t map_bytes, uint32_t* out_handle,
                             NevaMmioInfoV1* out_info, int64_t* out_mapped) {
    NevaDeviceResourceOpenV1 res_open = {
        .magic = NEVA_DEVICE_RESOURCE_OPEN_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(res_open),
        .resource_index = index,
        .expected_reset_generation = dev->reset_generation,
        .requested_rights = open_rights,
    };
    int64_t h = (int64_t)sys_rpc(
        dev->device_handle, DEVICE_RPC_OPEN_MMIO,
        (uint64_t)(uintptr_t)&res_open, sizeof(res_open));
    if (h <= 0 || h > UINT32_MAX) return -1;

    NevaMmioInfoV1 info = {0};
    if ((NevaStatus)(int64_t)sys_rpc(
            (uint32_t)h, MMIO_RPC_QUERY,
            (uint64_t)(uintptr_t)&info, sizeof(info)) != NEVA_STATUS_OK
        || info.magic != NEVA_MMIO_INFO_MAGIC || info.byte_length == 0U) {
        (void)sys_handle_close((uint32_t)h);
        return -1;
    }

    size_t req_len = map_bytes ? map_bytes : (size_t)info.byte_length;
    if (req_len > info.byte_length) req_len = (size_t)info.byte_length;
    NevaMmioMapV1 map = {
        .magic = NEVA_MMIO_MAP_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(map),
        .length = req_len,
        .flags = map_flags,
    };
    int64_t mapped = (int64_t)sys_rpc(
        (uint32_t)h, MMIO_RPC_MAP, (uint64_t)(uintptr_t)&map, sizeof(map));
    if (mapped <= 0) {
        (void)sys_handle_close((uint32_t)h);
        return -1;
    }
    if (out_handle) *out_handle = (uint32_t)h;
    if (out_info) *out_info = info;
    if (out_mapped) *out_mapped = mapped;
    return 0;
}

static int setup_pci_mmio_views(VirtioNetDevice* dev, uint32_t mmio_count) {
    NevaMmioInfoV1 bar0_info = {0};
    int64_t bar0_mapped = 0;
    uint32_t bar0_h = NEVA_INVALID_HANDLE;
    uint32_t rw_rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
        | HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT;
    if (open_and_map_mmio(dev, 0U, rw_rights, NEVA_MMIO_FLAGS_MASK, 0U,
                          &bar0_h, &bar0_info, &bar0_mapped) < 0) {
        return fail_stage("pci-bar0-map");
    }
    dev->pci_bar0 = (volatile uint8_t*)(uintptr_t)bar0_mapped;
    dev->pci_bar0_bytes = (size_t)bar0_info.byte_length;

    if (mmio_count < 2U) return fail_stage("pci-cfg-missing");
    NevaMmioInfoV1 cfg_info = {0};
    int64_t cfg_mapped = 0;
    // MMIO_RPC_MAP requires HANDLE_RIGHT_WRITE on the handle; region flags
    // (NEVA_MMIO_FLAG_READ | NEVA_MMIO_FLAG_DIRECT) keep PCI config read-only.
    if (open_and_map_mmio(dev, 1U, rw_rights, NEVA_MMIO_FLAG_READ, 4096U,
                          &dev->pci_cfg_handle, &cfg_info, &cfg_mapped) < 0) {
        return fail_stage("pci-cfg-map");
    }
    dev->pci_cfg = (const volatile uint8_t*)(uintptr_t)cfg_mapped;

    uint16_t pci_status = *(const volatile uint16_t*)(dev->pci_cfg + 0x06U);
    if ((pci_status & 0x0010U) == 0U) return fail_stage("pci-no-caps");

    uint8_t common_bar = 0xFFU;
    uint8_t ptr = (uint8_t)(*(dev->pci_cfg + 0x34U) & 0xFCU);
    for (uint32_t step = 0; step < 48U && ptr >= 0x40U && ptr <= 0xECU; step++) {
        uint8_t cap_id = *(dev->pci_cfg + ptr);
        uint8_t next = (uint8_t)(*(dev->pci_cfg + ptr + 1U) & 0xFCU);
        uint8_t cap_len = *(dev->pci_cfg + ptr + 2U);
        if (cap_id == 0x09U && cap_len >= 16U) {
            uint8_t cfg_type = *(dev->pci_cfg + ptr + 3U);
            uint8_t cap_bar = *(dev->pci_cfg + ptr + 4U);
            uint32_t cap_off = pci_cfg_read32(dev->pci_cfg, ptr + 8U);
            if (cfg_type == VIRTIO_PCI_CAP_COMMON_CFG
                && common_bar == 0xFFU
                && cap_off <= dev->pci_bar0_bytes
                && sizeof(VirtioPciCommonCfg) <= dev->pci_bar0_bytes - cap_off) {
                common_bar = cap_bar;
                dev->pci_common =
                    (volatile VirtioPciCommonCfg*)(dev->pci_bar0 + cap_off);
            }
        }
        if (next == ptr) break;
        ptr = next;
    }
    if (common_bar == 0xFFU || !dev->pci_common) return fail_stage("pci-common");

    ptr = (uint8_t)(*(dev->pci_cfg + 0x34U) & 0xFCU);
    for (uint32_t step = 0; step < 48U && ptr >= 0x40U && ptr <= 0xECU; step++) {
        uint8_t cap_id = *(dev->pci_cfg + ptr);
        uint8_t next = (uint8_t)(*(dev->pci_cfg + ptr + 1U) & 0xFCU);
        uint8_t cap_len = *(dev->pci_cfg + ptr + 2U);
        if (cap_id == 0x09U && cap_len >= 16U) {
            uint8_t cfg_type = *(dev->pci_cfg + ptr + 3U);
            uint8_t cap_bar = *(dev->pci_cfg + ptr + 4U);
            uint32_t cap_off = pci_cfg_read32(dev->pci_cfg, ptr + 8U);
            uint32_t cap_bytes = pci_cfg_read32(dev->pci_cfg, ptr + 12U);
            if (cap_bar == common_bar && cap_off < dev->pci_bar0_bytes) {
                if (cfg_type == VIRTIO_PCI_CAP_NOTIFY_CFG && cap_len >= 20U) {
                    dev->pci_notify_base = dev->pci_bar0 + cap_off;
                    dev->pci_notify_bytes =
                        (uint32_t)(dev->pci_bar0_bytes - cap_off);
                    dev->pci_notify_off_mult =
                        pci_cfg_read32(dev->pci_cfg, ptr + 16U);
                } else if (cfg_type == VIRTIO_PCI_CAP_ISR_CFG
                           && cap_off + 1U <= dev->pci_bar0_bytes) {
                    dev->pci_isr =
                        (const volatile uint8_t*)(dev->pci_bar0 + cap_off);
                } else if (cfg_type == VIRTIO_PCI_CAP_DEVICE_CFG
                           && cap_off + 8U <= dev->pci_bar0_bytes) {
                    uint32_t avail = (uint32_t)(dev->pci_bar0_bytes - cap_off);
                    dev->pci_device_cfg = dev->pci_bar0 + cap_off;
                    dev->pci_device_cfg_bytes =
                        cap_bytes < avail ? cap_bytes : avail;
                }
            }
        }
        if (next == ptr) break;
        ptr = next;
    }
    if (!dev->pci_notify_base || !dev->pci_isr || !dev->pci_device_cfg) {
        return fail_stage("pci-caps");
    }
    return 0;
}

static uint32_t open_scoped_or_catalog_device(void) {
    uint32_t direct = startup_handle("device", NEVA_OBJECT_TYPE_DEVICE);
    if (direct != NEVA_INVALID_HANDLE) return direct;

    uint32_t catalog = startup_handle(
        "devices", NEVA_OBJECT_TYPE_DEVICE_CATALOG);
    if (!catalog) {
        (void)fail_stage("catalog");
        return NEVA_INVALID_HANDLE;
    }
    NevaDeviceCatalogInfoV1 info;
    struct {
        NevaDeviceCatalogListV1 header;
        NevaDeviceCatalogEntryV1 entries[16];
    } listing = {
        .header = {
            .magic = NEVA_DEVICE_CATALOG_LIST_MAGIC,
            .version = NEVA_DEVICE_ABI_VERSION,
            .size = sizeof(NevaDeviceCatalogListV1),
            .entry_capacity = 16,
        },
    };
    if ((NevaStatus)(int64_t)sys_rpc(
            catalog, DEVICE_CATALOG_RPC_QUERY,
            (uint64_t)(uintptr_t)&info, sizeof(info)) != NEVA_STATUS_OK) {
        (void)fail_stage("catalog-query");
        return NEVA_INVALID_HANDLE;
    }
    listing.header.expected_generation = info.generation;
    if ((NevaStatus)(int64_t)sys_rpc(
            catalog, DEVICE_CATALOG_RPC_LIST,
            (uint64_t)(uintptr_t)&listing, sizeof(listing)) != NEVA_STATUS_OK) {
        (void)fail_stage("catalog-list");
        return NEVA_INVALID_HANDLE;
    }
    int selected = -1;
    for (uint16_t i = 0; i < listing.header.entry_count; i++) {
        if (listing.entries[i].hardware_id == NEVA_HW_ID_VIRTIO_NET_PCI) {
            selected = i;
            break;
        }
        if (selected < 0
            && (listing.entries[i].hardware_id == NEVA_HW_ID_VIRTIO_NET
                || (listing.entries[i].hardware_id == 0
                    && listing.entries[i].device_class == NEVA_DEVICE_NETWORK))) {
            selected = i;
        }
    }
    if (selected < 0) return NEVA_INVALID_HANDLE;

    NevaDeviceCatalogEntryV1* entry = &listing.entries[selected];
    NevaDeviceCatalogOpenV1 open = {
        .magic = NEVA_DEVICE_CATALOG_OPEN_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(open),
        .expected_device_id = entry->device_id,
        .expected_generation = info.generation,
        .entry_index = (uint16_t)selected,
        .requested_rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
            | HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_ADMIN,
    };
    int64_t device = (int64_t)sys_rpc(
        catalog, DEVICE_CATALOG_RPC_OPEN,
        (uint64_t)(uintptr_t)&open, sizeof(open));
    if (device <= 0 || device > UINT32_MAX) {
        (void)fail_stage("device-open");
        return NEVA_INVALID_HANDLE;
    }
    return (uint32_t)device;
}

static int open_device_resources(VirtioNetDevice* dev) {
    dev->device_handle = open_scoped_or_catalog_device();
    if (!dev->device_handle) return -1;

    NevaDeviceInfoV1 device_info;
    if ((NevaStatus)(int64_t)sys_rpc(
            dev->device_handle, DEVICE_RPC_QUERY,
            (uint64_t)(uintptr_t)&device_info, sizeof(device_info))
            != NEVA_STATUS_OK
        || device_info.device_class != NEVA_DEVICE_NETWORK
        || device_info.irq_count != 1 || device_info.mmio_count == 0U) {
        return fail_stage("device-query");
    }
    dev->reset_generation = device_info.reset_generation;
    dev->is_pci =
        (device_info.hardware_id == NEVA_HW_ID_VIRTIO_NET_PCI) ? 1U : 0U;

    NevaDeviceResourceOpenV1 resource = {
        .magic = NEVA_DEVICE_RESOURCE_OPEN_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(resource),
        .expected_reset_generation = device_info.reset_generation,
        .requested_rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
            | HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_ADMIN,
    };
    int64_t irq = (int64_t)sys_rpc(
        dev->device_handle, DEVICE_RPC_OPEN_IRQ,
        (uint64_t)(uintptr_t)&resource, sizeof(resource));
    if (irq <= 0 || irq > UINT32_MAX) return fail_stage("irq-open");
    dev->irq_handle = (uint32_t)irq;

    NevaIrqInfoV1 irq_info;
    if ((NevaStatus)(int64_t)sys_rpc(
            dev->irq_handle, IRQ_RPC_QUERY,
            (uint64_t)(uintptr_t)&irq_info, sizeof(irq_info))
            != NEVA_STATUS_OK) {
        return fail_stage("irq-query");
    }
    int64_t event = sys_event_create(0, 1);
    if (event <= 0 || event > UINT32_MAX) return fail_stage("irq-event");
    dev->irq_event = (uint32_t)event;

    NevaIrqBindV1 bind = {
        .magic = NEVA_IRQ_BIND_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(bind),
        .event_handle = dev->irq_event,
        .expected_generation = irq_info.generation,
        .flags = NEVA_IRQ_FLAG_MASK_ON_DELIVERY,
    };
    int64_t generation = (int64_t)sys_rpc(
        dev->irq_handle, IRQ_RPC_BIND_EVENT,
        (uint64_t)(uintptr_t)&bind, sizeof(bind));
    if (generation <= 0 || generation > UINT32_MAX) {
        return fail_stage("irq-bind");
    }
    dev->irq_generation = (uint32_t)generation;

    if (dev->is_pci) {
        if (setup_pci_mmio_views(dev, device_info.mmio_count) < 0) {
            return -1;
        }
    } else {
        resource.requested_rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
            | HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT;
        int64_t mmio = (int64_t)sys_rpc(
            dev->device_handle, DEVICE_RPC_OPEN_MMIO,
            (uint64_t)(uintptr_t)&resource, sizeof(resource));
        NevaMmioMapV1 map = {
            .magic = NEVA_MMIO_MAP_MAGIC,
            .version = NEVA_DEVICE_ABI_VERSION,
            .size = sizeof(map),
            .length = 0x200,
            .flags = NEVA_MMIO_FLAGS_MASK,
        };
        int64_t mapped = mmio > 0 ? (int64_t)sys_rpc(
            (uint32_t)mmio, MMIO_RPC_MAP,
            (uint64_t)(uintptr_t)&map, sizeof(map)) : -1;
        if (mapped <= 0) return fail_stage("mmio-map");
        dev->registers = (volatile uint32_t*)(uintptr_t)mapped;
    }

    NevaDmaDomainCreateV1 create = {
        .magic = NEVA_DMA_DOMAIN_CREATE_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(create),
        .mode_ceiling = NEVA_DMA_BOUNCE,
        .maximum_buffers = 1,
        .maximum_bytes = VNET_DMA_BYTES,
    };
    int64_t domain = (int64_t)sys_rpc(
        dev->device_handle, DEVICE_RPC_OPEN_DMA_DOMAIN,
        (uint64_t)(uintptr_t)&create, sizeof(create));
    NevaDmaAllocateV1 allocate = {
        .magic = NEVA_DMA_ALLOC_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(allocate),
        .byte_length = VNET_DMA_BYTES,
        .alignment = 4096,
        .flags = NEVA_DMA_FLAGS_MASK,
    };
    int64_t buffer = domain > 0 ? (int64_t)sys_rpc(
        (uint32_t)domain, DMA_DOMAIN_RPC_ALLOCATE,
        (uint64_t)(uintptr_t)&allocate, sizeof(allocate)) : -1;
    NevaDmaBufferInfoV1 buffer_info;
    if (buffer <= 0 || buffer > UINT32_MAX
        || (NevaStatus)(int64_t)sys_rpc(
               (uint32_t)buffer, DMA_BUFFER_RPC_QUERY,
               (uint64_t)(uintptr_t)&buffer_info, sizeof(buffer_info))
               != NEVA_STATUS_OK) {
        return fail_stage("dma-allocate");
    }
    int64_t dma = (int64_t)sys_rpc(
        (uint32_t)buffer, DMA_BUFFER_RPC_MAP_CPU, 0, 0);
    if (dma <= 0) return fail_stage("dma-map");
    dev->dma = (uint8_t*)(uintptr_t)dma;
    dev->dma_address = buffer_info.device_address;
    dev->dma_handle = (uint32_t)buffer;
    dev->dma_sync_generation = buffer_info.sync_generation;
    dev->dma_coherent =
        (buffer_info.flags & NEVA_DMA_FLAG_COHERENT) != 0U ? 1U : 0U;
    return 0;
}

static void net_dma_sync(VirtioNetDevice* dev, uint32_t method,
                         uint64_t offset, uint64_t length) {
    if (!dev || !dev->dma_handle || length == 0) return;
    if (dev->dma_coherent) {
        neva_memory_barrier();
        return;
    }
    NevaDmaSyncV1 sync = {
        .magic = NEVA_DMA_SYNC_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(sync),
        .offset = offset,
        .length = length,
        .expected_generation = dev->dma_sync_generation,
    };
    if ((NevaStatus)(int64_t)sys_rpc(
            dev->dma_handle, method,
            (uint64_t)(uintptr_t)&sync, sizeof(sync)) == NEVA_STATUS_OK) {
        dev->dma_sync_generation++;
        if (dev->dma_sync_generation == 0) dev->dma_sync_generation = 1;
    }
}

static uint64_t read_features(VirtioNetDevice* dev) {
    if (dev->is_pci) {
        dev->pci_common->device_feature_select = 0U;
        neva_memory_barrier();
        uint64_t features = dev->pci_common->device_feature;
        dev->pci_common->device_feature_select = 1U;
        neva_memory_barrier();
        features |= (uint64_t)dev->pci_common->device_feature << 32;
        return features;
    }
    reg_write(dev, VIRTIO_MMIO_DEVICE_FEATURES_SEL, 0);
    uint64_t features = reg_read(dev, VIRTIO_MMIO_DEVICE_FEATURES);
    if (dev->version == 2) {
        reg_write(dev, VIRTIO_MMIO_DEVICE_FEATURES_SEL, 1);
        features |= (uint64_t)reg_read(dev, VIRTIO_MMIO_DEVICE_FEATURES) << 32;
    }
    return features;
}

static void write_features(VirtioNetDevice* dev, uint64_t accepted) {
    if (dev->is_pci) {
        dev->pci_common->driver_feature_select = 0U;
        dev->pci_common->driver_feature = (uint32_t)accepted;
        dev->pci_common->driver_feature_select = 1U;
        dev->pci_common->driver_feature = (uint32_t)(accepted >> 32);
        neva_memory_barrier();
        return;
    }
    reg_write(dev, VIRTIO_MMIO_DRIVER_FEATURES_SEL, 0);
    reg_write(dev, VIRTIO_MMIO_DRIVER_FEATURES, (uint32_t)accepted);
    if (dev->version == 2) {
        reg_write(dev, VIRTIO_MMIO_DRIVER_FEATURES_SEL, 1);
        reg_write(dev, VIRTIO_MMIO_DRIVER_FEATURES, (uint32_t)(accepted >> 32));
    }
}

static int setup_queue(VirtioNetDevice* dev, uint32_t queue,
                       uint32_t descriptor_offset, uint32_t available_offset,
                       uint32_t used_offset) {
    uint64_t descriptor = dev->dma_address + descriptor_offset;
    uint64_t available = dev->dma_address + available_offset;
    uint64_t used = dev->dma_address + used_offset;
    if (dev->is_pci) {
        dev->pci_common->queue_select = (uint16_t)queue;
        neva_memory_barrier();
        if (dev->pci_common->queue_size < VNET_QUEUE_SIZE) return -1;
        dev->pci_common->queue_size = VNET_QUEUE_SIZE;
        dev->pci_common->queue_msix_vector = 0xFFFFU;
        dev->pci_common->queue_desc_lo = (uint32_t)descriptor;
        dev->pci_common->queue_desc_hi = (uint32_t)(descriptor >> 32);
        dev->pci_common->queue_avail_lo = (uint32_t)available;
        dev->pci_common->queue_avail_hi = (uint32_t)(available >> 32);
        dev->pci_common->queue_used_lo = (uint32_t)used;
        dev->pci_common->queue_used_hi = (uint32_t)(used >> 32);
        uint16_t noff = dev->pci_common->queue_notify_off;
        if (queue >= 2U
            || (uint32_t)noff * dev->pci_notify_off_mult + sizeof(uint16_t)
                > dev->pci_notify_bytes) {
            return -1;
        }
        dev->pci_queue_notify_off[queue] = noff;
        neva_memory_barrier();
        dev->pci_common->queue_enable = 1U;
        neva_memory_barrier();
        return 0;
    }

    reg_write(dev, VIRTIO_MMIO_QUEUE_SEL, queue);
    if (reg_read(dev, VIRTIO_MMIO_QUEUE_NUM_MAX) < VNET_QUEUE_SIZE) return -1;
    reg_write(dev, VIRTIO_MMIO_QUEUE_NUM, VNET_QUEUE_SIZE);
    if (dev->version == 1) {
        if ((descriptor & 4095U) != 0 || (descriptor >> 12) > UINT32_MAX) {
            return -1;
        }
        reg_write(dev, VIRTIO_MMIO_GUEST_PAGE_SIZE, 4096);
        reg_write(dev, VIRTIO_MMIO_QUEUE_ALIGN, 4096);
        reg_write(dev, VIRTIO_MMIO_QUEUE_PFN, (uint32_t)(descriptor >> 12));
    } else {
        reg_write(dev, VIRTIO_MMIO_QUEUE_DESC_LOW, (uint32_t)descriptor);
        reg_write(dev, VIRTIO_MMIO_QUEUE_DESC_HIGH, (uint32_t)(descriptor >> 32));
        reg_write(dev, VIRTIO_MMIO_QUEUE_AVAIL_LOW, (uint32_t)available);
        reg_write(dev, VIRTIO_MMIO_QUEUE_AVAIL_HIGH, (uint32_t)(available >> 32));
        reg_write(dev, VIRTIO_MMIO_QUEUE_USED_LOW, (uint32_t)used);
        reg_write(dev, VIRTIO_MMIO_QUEUE_USED_HIGH, (uint32_t)(used >> 32));
        reg_write(dev, VIRTIO_MMIO_QUEUE_READY, 1);
    }
    return 0;
}

static int setup_device(VirtioNetDevice* dev) {
    if (dev->is_pci) {
        dev->version = 2U;
    } else {
        if (reg_read(dev, VIRTIO_MMIO_MAGIC_VALUE) != VIRTIO_MAGIC
            || reg_read(dev, VIRTIO_MMIO_DEVICE_ID) != VIRTIO_DEVICE_NETWORK) {
            return fail_stage("virtio-identity");
        }
        dev->version = reg_read(dev, VIRTIO_MMIO_VERSION);
        if (dev->version != 1 && dev->version != 2) {
            return fail_stage("virtio-version");
        }
    }
    transport_set_status(dev, 0U);
    neva_memory_barrier();
    for (uint32_t spin = 0; spin < 1000000U
                            && transport_get_status(dev) != 0U; spin++) {
        if ((spin & 0xFFFFU) == 0) sys_yield();
    }
    if (transport_get_status(dev) != 0U) {
        return fail_stage("virtio-reset");
    }
    uint8_t status = VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER;
    transport_set_status(dev, status);
    uint64_t offered = read_features(dev);
    if (dev->version == 2 && (offered & VIRTIO_F_VERSION_1) == 0) {
        return fail_stage("virtio-modern");
    }
    uint64_t accepted = offered & (VIRTIO_NET_F_MAC | VIRTIO_NET_F_STATUS);
    if (dev->version == 2) accepted |= VIRTIO_F_VERSION_1;
    write_features(dev, accepted);
    if (dev->version == 2) {
        status |= VIRTIO_STATUS_FEATURES_OK;
        transport_set_status(dev, status);
        if ((transport_get_status(dev) & VIRTIO_STATUS_FEATURES_OK) == 0U) {
            transport_set_status(dev, status | VIRTIO_STATUS_FAILED);
            return fail_stage("virtio-features");
        }
    }
    if (setup_queue(dev, 0, VNET_RX_DESC_OFFSET, VNET_RX_AVAIL_OFFSET,
                    VNET_RX_USED_OFFSET) < 0
        || setup_queue(dev, 1, VNET_TX_DESC_OFFSET, VNET_TX_AVAIL_OFFSET,
                       VNET_TX_USED_OFFSET) < 0) {
        return fail_stage("virtio-queues");
    }
    VringDescriptor* descriptors = (VringDescriptor*)(
        dev->dma + VNET_RX_DESC_OFFSET);
    VringAvailable* available = (VringAvailable*)(
        dev->dma + VNET_RX_AVAIL_OFFSET);
    for (uint32_t i = 0; i < VNET_QUEUE_SIZE; i++) {
        descriptors[i] = (VringDescriptor){
            .address = dev->dma_address + VNET_RX_DATA_OFFSET
                + i * VNET_RX_SLOT_BYTES,
            .length = VNET_RX_SLOT_BYTES,
            .flags = VRING_DESC_F_WRITE,
        };
        available->ring[i] = (uint16_t)i;
    }
    dev->rx_available = VNET_QUEUE_SIZE;
    available->index = dev->rx_available;

    // Suppress TX-completion interrupts; TX slots are reclaimed in batches.
    VringAvailable* tx_avail = (VringAvailable*)(
        dev->dma + VNET_TX_AVAIL_OFFSET);
    tx_avail->flags = VRING_AVAIL_F_NO_INTERRUPT;

    neva_memory_barrier();
    net_dma_sync(dev, DMA_BUFFER_RPC_SYNC_FOR_DEVICE, VNET_RX_DESC_OFFSET,
                 VNET_RX_USED_OFFSET - VNET_RX_DESC_OFFSET);
    net_dma_sync(dev, DMA_BUFFER_RPC_SYNC_FOR_DEVICE, VNET_TX_AVAIL_OFFSET,
                 sizeof(VringAvailable));
    status |= VIRTIO_STATUS_DRIVER_OK;
    transport_set_status(dev, status);
    transport_notify_queue(dev, 0U);

    uint32_t mac_low = transport_net_cfg_read32(dev, 0U);
    uint32_t mac_high = transport_net_cfg_read32(dev, 4U);
    dev->mac[0] = (uint8_t)mac_low;
    dev->mac[1] = (uint8_t)(mac_low >> 8);
    dev->mac[2] = (uint8_t)(mac_low >> 16);
    dev->mac[3] = (uint8_t)(mac_low >> 24);
    dev->mac[4] = (uint8_t)mac_high;
    dev->mac[5] = (uint8_t)(mac_high >> 8);
    dev->link_up = (accepted & VIRTIO_NET_F_STATUS) != 0
        ? (uint8_t)((mac_high >> 16) & 1U) : 1U;
    return 0;
}

static int virtio_net_query_info(void* ctx, NevaNetHwInfo* out) {
    const VirtioNetDevice* dev = (const VirtioNetDevice*)ctx;
    if (!dev || !out) return -1;
    *out = (NevaNetHwInfo){
        .link_up = dev->link_up,
        .reset_generation = dev->reset_generation,
        .capabilities = NEVA_NET_CAPS_MASK,
    };
    memcpy(out->mac, dev->mac, sizeof(out->mac));
    return 0;
}

static void virtio_net_reclaim_tx(VirtioNetDevice* dev) {
    if (dev->tx_slot_in_use == 0U) return;
    VringUsed* used = (VringUsed*)(dev->dma + VNET_TX_USED_OFFSET);
    if (!dev->dma_coherent) {
        net_dma_sync(dev, DMA_BUFFER_RPC_SYNC_FOR_CPU, VNET_TX_USED_OFFSET,
                     sizeof(VringUsed));
    }
    neva_memory_barrier();
    uint16_t u_idx = used->index;
    while (dev->tx_used != u_idx) {
        VringUsedElement elem = used->ring[dev->tx_used % VNET_QUEUE_SIZE];
        dev->tx_used++;
        uint32_t slot = (dev->version == 2U) ? elem.id : (elem.id / 2U);
        if (slot < VNET_TX_SLOTS) {
            dev->tx_slot_in_use &= ~(1U << slot);
        }
    }
}

static void virtio_net_tx_notify(void* ctx) {
    VirtioNetDevice* dev = (VirtioNetDevice*)ctx;
    if (!dev || !dev->tx_pending_notify) return;
    VringAvailable* available = (VringAvailable*)(
        dev->dma + VNET_TX_AVAIL_OFFSET);
    neva_memory_barrier();
    available->index = dev->tx_available;
    neva_memory_barrier();
    net_dma_sync(dev, DMA_BUFFER_RPC_SYNC_FOR_DEVICE, VNET_TX_AVAIL_OFFSET,
                 sizeof(VringAvailable));
    dev->tx_pending_notify = 0U;
    transport_notify_queue(dev, 1U);
}

static int virtio_net_tx_frame(void* ctx, const uint8_t* frame,
                               uint32_t length) {
    VirtioNetDevice* dev = (VirtioNetDevice*)ctx;
    if (!dev || !frame || length == 0 || length > NEVA_PACKET_BYTES_MAX) {
        return -1;
    }
    uint32_t in_use = dev->tx_slot_in_use;
    if (in_use != 0U
        && (dev->dma_coherent
            || (uint32_t)__builtin_popcount(in_use) >= (VNET_TX_SLOTS / 2U))) {
        virtio_net_reclaim_tx(dev);
    }
    uint32_t free_mask = (~dev->tx_slot_in_use) & ((1U << VNET_TX_SLOTS) - 1U);
    if (free_mask == 0U) {
        if (dev->tx_pending_notify) virtio_net_tx_notify(dev);
        for (uint32_t attempt = 0; attempt < 2048U; attempt++) {
            virtio_net_reclaim_tx(dev);
            free_mask = (~dev->tx_slot_in_use) & ((1U << VNET_TX_SLOTS) - 1U);
            if (free_mask != 0U) break;
            if ((attempt & 0x3FU) == 0x3FU) sys_yield();
        }
        if (free_mask == 0U) return -1;
    }
    uint32_t slot = (uint32_t)__builtin_ctz(free_mask);

    VringDescriptor* descriptors = (VringDescriptor*)(
        dev->dma + VNET_TX_DESC_OFFSET);
    VringAvailable* available = (VringAvailable*)(
        dev->dma + VNET_TX_AVAIL_OFFSET);
    uint32_t header_bytes = virtio_net_header_bytes(dev);
    uint32_t slot_offset = VNET_TX_DATA_OFFSET + slot * VNET_TX_SLOT_BYTES;
    uint8_t* packet = dev->dma + slot_offset;
    memset(packet, 0, header_bytes);
    memcpy(packet + header_bytes, frame, length);

    uint16_t desc_head;
    uint32_t desc_count;
    if (dev->version == 2U) {
        desc_head = (uint16_t)slot;
        desc_count = 1U;
        descriptors[desc_head] = (VringDescriptor){
            .address = dev->dma_address + slot_offset,
            .length = header_bytes + length,
            .flags = 0U,
            .next = 0U,
        };
    } else {
        desc_head = (uint16_t)(slot * 2U);
        desc_count = 2U;
        descriptors[desc_head] = (VringDescriptor){
            .address = dev->dma_address + slot_offset,
            .length = header_bytes,
            .flags = VRING_DESC_F_NEXT,
            .next = (uint16_t)(desc_head + 1U),
        };
        descriptors[desc_head + 1U] = (VringDescriptor){
            .address = dev->dma_address + slot_offset + header_bytes,
            .length = length,
        };
    }
    dev->tx_slot_in_use |= (1U << slot);
    available->ring[dev->tx_available % VNET_QUEUE_SIZE] = desc_head;
    dev->tx_available++;
    dev->tx_pending_notify = 1U;

    net_dma_sync(dev, DMA_BUFFER_RPC_SYNC_FOR_DEVICE, slot_offset,
                 header_bytes + length);
    net_dma_sync(dev, DMA_BUFFER_RPC_SYNC_FOR_DEVICE,
                 VNET_TX_DESC_OFFSET + desc_head * sizeof(VringDescriptor),
                 desc_count * sizeof(VringDescriptor));
    return 0;
}

static void virtio_net_rx_notify(void* ctx) {
    VirtioNetDevice* dev = (VirtioNetDevice*)ctx;
    if (!dev || !dev->rx_reposted) return;
    VringAvailable* available = (VringAvailable*)(
        dev->dma + VNET_RX_AVAIL_OFFSET);
    neva_memory_barrier();
    available->index = dev->rx_available;
    neva_memory_barrier();
    net_dma_sync(dev, DMA_BUFFER_RPC_SYNC_FOR_DEVICE, VNET_RX_AVAIL_OFFSET,
                 sizeof(VringAvailable));
    dev->rx_reposted = 0U;
    transport_notify_queue(dev, 0U);
}

static int virtio_net_rx_poll(void* ctx, uint8_t* frame_buf, uint32_t max_len,
                              uint32_t* out_len) {
    VirtioNetDevice* dev = (VirtioNetDevice*)ctx;
    if (!dev || !frame_buf || !out_len) return -1;
    VringUsed* used = (VringUsed*)(dev->dma + VNET_RX_USED_OFFSET);
    VringAvailable* available = (VringAvailable*)(
        dev->dma + VNET_RX_AVAIL_OFFSET);
    if (dev->rx_used == dev->rx_used_cached) {
        net_dma_sync(dev, DMA_BUFFER_RPC_SYNC_FOR_CPU, VNET_RX_USED_OFFSET,
                     sizeof(VringUsed));
        neva_memory_barrier();
        dev->rx_used_cached = used->index;
    }
    while (dev->rx_used != dev->rx_used_cached) {
        VringUsedElement element = used->ring[dev->rx_used % VNET_QUEUE_SIZE];
        uint32_t descriptor = element.id;
        dev->rx_used++;
        if (descriptor >= VNET_QUEUE_SIZE) continue;
        uint32_t header_bytes = virtio_net_header_bytes(dev);
        uint32_t rx_offset = VNET_RX_DATA_OFFSET
            + descriptor * VNET_RX_SLOT_BYTES;
        const uint8_t* packet = dev->dma + rx_offset;
        uint32_t length = element.length > header_bytes
            ? element.length - header_bytes : 0;
        int copied = 0;
        if (length != 0 && length <= max_len) {
            net_dma_sync(dev, DMA_BUFFER_RPC_SYNC_FOR_CPU, rx_offset,
                         header_bytes + length);
            memcpy(frame_buf, packet + header_bytes, length);
            *out_len = length;
            copied = 1;
        }
        available->ring[dev->rx_available % VNET_QUEUE_SIZE] =
            (uint16_t)descriptor;
        dev->rx_available++;
        dev->rx_reposted = 1U;
        if (copied) return 1;
    }
    if (dev->rx_reposted) {
        virtio_net_rx_notify(dev);
    }
    return 0;
}

static void virtio_net_set_client_event(void* ctx, uint32_t event_handle) {
    VirtioNetDevice* dev = (VirtioNetDevice*)ctx;
    if (dev) __atomic_store_n(&dev->client_event, event_handle, __ATOMIC_RELEASE);
}

static void virtio_net_set_wake_event(void* ctx, uint32_t event_handle) {
    VirtioNetDevice* dev = (VirtioNetDevice*)ctx;
    if (dev) __atomic_store_n(&dev->wake_event, event_handle, __ATOMIC_RELEASE);
}

static void virtio_net_irq_thread(uint64_t arg) {
    VirtioNetDevice* dev = (VirtioNetDevice*)(uintptr_t)arg;
    while (1) {
        if (sys_event_wait(dev->irq_event, NEVA_DEADLINE_INFINITE, 0)
            == NEVA_STATUS_OK) {
            __atomic_store_n(&dev->irq_pending, 1U, __ATOMIC_RELEASE);
            uint32_t wake = __atomic_load_n(&dev->wake_event, __ATOMIC_ACQUIRE);
            if (wake != 0) (void)sys_event_signal(wake, 1);
        }
    }
}

static void virtio_net_service_irq(void* ctx) {
    VirtioNetDevice* dev = (VirtioNetDevice*)ctx;
    if (!dev || !dev->irq_handle) return;
    if (dev->irq_thread_started) {
        if (__atomic_load_n(&dev->irq_pending, __ATOMIC_ACQUIRE) == 0) {
            return;
        }
        __atomic_store_n(&dev->irq_pending, 0U, __ATOMIC_RELEASE);
    } else if (sys_event_wait(dev->irq_event, 0, EVENT_WAIT_NONBLOCK)
               != NEVA_STATUS_OK) {
        return;
    }
    (void)transport_read_ack_isr(dev);
    dev->irq_count++;
    NevaIrqCompleteV1 complete = {
        .magic = NEVA_IRQ_COMPLETE_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(complete),
        .expected_generation = dev->irq_generation,
        .observed_count = dev->irq_count,
    };
    (void)sys_rpc(dev->irq_handle, IRQ_RPC_COMPLETE,
                  (uint64_t)(uintptr_t)&complete, sizeof(complete));
}

static int virtio_net_has_pending_irq(void* ctx) {
    const VirtioNetDevice* dev = (const VirtioNetDevice*)ctx;
    if (!dev || !dev->irq_handle || !dev->irq_thread_started) return 0;
    return __atomic_load_n(&dev->irq_pending, __ATOMIC_ACQUIRE) != 0U;
}

static const NevaNetHwOps g_virtio_net_ops = {
    .query_info = virtio_net_query_info,
    .tx_frame = virtio_net_tx_frame,
    .rx_poll = virtio_net_rx_poll,
    .service_irq = virtio_net_service_irq,
    .has_pending_irq = virtio_net_has_pending_irq,
    .rx_notify = virtio_net_rx_notify,
    .tx_notify = virtio_net_tx_notify,
    .set_client_event = virtio_net_set_client_event,
    .set_wake_event = virtio_net_set_wake_event,
};

void main(void) {
    if (open_device_resources(&g_dev) < 0 || setup_device(&g_dev) < 0) {
        sys_exit(1);
    }
    NevaThreadCreateV1 irq_req = {
        .magic = NEVA_THREAD_CREATE_MAGIC,
        .version = NEVA_THREAD_CREATE_VERSION,
        .size = sizeof(irq_req),
        .entry = (uint64_t)(uintptr_t)virtio_net_irq_thread,
        .stack = (uint64_t)(uintptr_t)(g_irq_stack + sizeof(g_irq_stack)),
        .arg = (uint64_t)(uintptr_t)&g_dev,
    };
    if (sys_thread_create(&irq_req) > 0) {
        g_dev.irq_thread_started = 1;
    }
    neva_log_ok("DRV_VIRTIO_NET: ready");
    if (neva_net_port_run_service(&g_virtio_net_ops, &g_dev, "net0") < 0) {
        sys_exit(1);
    }
}
