#include "libneva.h"

#include "device_abi.h"
#include "net_port/net_port.h"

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
#define VNET_DMA_BYTES 143360U
#define VNET_HEADER_LEGACY_BYTES 10U
#define VNET_HEADER_MODERN_BYTES 12U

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
    uint8_t* dma;
    uint64_t dma_address;
    uint32_t dma_handle;
    uint32_t dma_sync_generation;
    uint32_t device_handle;
    uint32_t irq_handle;
    uint32_t irq_event;
    uint32_t irq_generation;
    uint32_t reset_generation;
    uint32_t version;
    uint16_t rx_used;
    uint16_t tx_available;
    uint16_t tx_used;
    uint32_t tx_slot_in_use;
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

static uint32_t virtio_net_header_bytes(const VirtioNetDevice* dev) {
    return dev->version == 2U ? VNET_HEADER_MODERN_BYTES
                              : VNET_HEADER_LEGACY_BYTES;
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
        NevaDeviceCatalogEntryV1 entries[8];
    } listing = {
        .header = {
            .magic = NEVA_DEVICE_CATALOG_LIST_MAGIC,
            .version = NEVA_DEVICE_ABI_VERSION,
            .size = sizeof(NevaDeviceCatalogListV1),
            .entry_capacity = 8,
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
        if (listing.entries[i].hardware_id == NEVA_HW_ID_VIRTIO_NET
            || (listing.entries[i].hardware_id == 0
                && listing.entries[i].device_class == NEVA_DEVICE_NETWORK)) {
            selected = i;
            break;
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
        || device_info.irq_count != 1 || device_info.mmio_count != 1) {
        return fail_stage("device-query");
    }
    dev->reset_generation = device_info.reset_generation;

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
    return 0;
}

static void net_dma_sync(VirtioNetDevice* dev, uint32_t method,
                         uint64_t offset, uint64_t length) {
    if (!dev || !dev->dma_handle || length == 0) return;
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
    reg_write(dev, VIRTIO_MMIO_DEVICE_FEATURES_SEL, 0);
    uint64_t features = reg_read(dev, VIRTIO_MMIO_DEVICE_FEATURES);
    if (dev->version == 2) {
        reg_write(dev, VIRTIO_MMIO_DEVICE_FEATURES_SEL, 1);
        features |= (uint64_t)reg_read(dev, VIRTIO_MMIO_DEVICE_FEATURES) << 32;
    }
    return features;
}

static int setup_queue(VirtioNetDevice* dev, uint32_t queue,
                       uint32_t descriptor_offset, uint32_t available_offset,
                       uint32_t used_offset) {
    reg_write(dev, VIRTIO_MMIO_QUEUE_SEL, queue);
    if (reg_read(dev, VIRTIO_MMIO_QUEUE_NUM_MAX) < VNET_QUEUE_SIZE) return -1;
    reg_write(dev, VIRTIO_MMIO_QUEUE_NUM, VNET_QUEUE_SIZE);
    uint64_t descriptor = dev->dma_address + descriptor_offset;
    uint64_t available = dev->dma_address + available_offset;
    uint64_t used = dev->dma_address + used_offset;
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
    if (reg_read(dev, VIRTIO_MMIO_MAGIC_VALUE) != VIRTIO_MAGIC
        || reg_read(dev, VIRTIO_MMIO_DEVICE_ID) != VIRTIO_DEVICE_NETWORK) {
        return fail_stage("virtio-identity");
    }
    dev->version = reg_read(dev, VIRTIO_MMIO_VERSION);
    if (dev->version != 1 && dev->version != 2) {
        return fail_stage("virtio-version");
    }
    reg_write(dev, VIRTIO_MMIO_STATUS, 0);
    neva_memory_barrier();
    for (uint32_t spin = 0; spin < 1000000U
                            && reg_read(dev, VIRTIO_MMIO_STATUS) != 0; spin++) {
        if ((spin & 0xFFFFU) == 0) sys_yield();
    }
    if (reg_read(dev, VIRTIO_MMIO_STATUS) != 0) {
        return fail_stage("virtio-reset");
    }
    uint32_t status = VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER;
    reg_write(dev, VIRTIO_MMIO_STATUS, status);
    uint64_t offered = read_features(dev);
    if (dev->version == 2 && (offered & VIRTIO_F_VERSION_1) == 0) {
        return fail_stage("virtio-modern");
    }
    uint64_t accepted = offered & (VIRTIO_NET_F_MAC | VIRTIO_NET_F_STATUS);
    if (dev->version == 2) accepted |= VIRTIO_F_VERSION_1;
    reg_write(dev, VIRTIO_MMIO_DRIVER_FEATURES_SEL, 0);
    reg_write(dev, VIRTIO_MMIO_DRIVER_FEATURES, (uint32_t)accepted);
    if (dev->version == 2) {
        reg_write(dev, VIRTIO_MMIO_DRIVER_FEATURES_SEL, 1);
        reg_write(dev, VIRTIO_MMIO_DRIVER_FEATURES, (uint32_t)(accepted >> 32));
        status |= VIRTIO_STATUS_FEATURES_OK;
        reg_write(dev, VIRTIO_MMIO_STATUS, status);
        if ((reg_read(dev, VIRTIO_MMIO_STATUS) & VIRTIO_STATUS_FEATURES_OK)
            == 0) {
            reg_write(dev, VIRTIO_MMIO_STATUS, status | VIRTIO_STATUS_FAILED);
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
    available->index = VNET_QUEUE_SIZE;
    neva_memory_barrier();
    net_dma_sync(dev, DMA_BUFFER_RPC_SYNC_FOR_DEVICE, VNET_RX_DESC_OFFSET,
                 VNET_RX_USED_OFFSET - VNET_RX_DESC_OFFSET);
    status |= VIRTIO_STATUS_DRIVER_OK;
    reg_write(dev, VIRTIO_MMIO_STATUS, status);
    reg_write(dev, VIRTIO_MMIO_QUEUE_NOTIFY, 0);

    uint32_t mac_low = reg_read(dev, VIRTIO_MMIO_CONFIG);
    uint32_t mac_high = reg_read(dev, VIRTIO_MMIO_CONFIG + 4);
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
    VringUsed* used = (VringUsed*)(dev->dma + VNET_TX_USED_OFFSET);
    net_dma_sync(dev, DMA_BUFFER_RPC_SYNC_FOR_CPU, VNET_TX_USED_OFFSET,
                 sizeof(VringUsed));
    neva_memory_barrier();
    while (dev->tx_used != used->index) {
        VringUsedElement elem = used->ring[dev->tx_used % VNET_QUEUE_SIZE];
        dev->tx_used++;
        uint32_t slot = elem.id / 2U;
        if (slot < VNET_TX_SLOTS) {
            dev->tx_slot_in_use &= ~(1U << slot);
        }
    }
}

static int virtio_net_tx_frame(void* ctx, const uint8_t* frame,
                               uint32_t length) {
    VirtioNetDevice* dev = (VirtioNetDevice*)ctx;
    if (!dev || !frame || length == 0 || length > NEVA_PACKET_BYTES_MAX) {
        return -1;
    }
    virtio_net_reclaim_tx(dev);
    uint32_t slot = VNET_TX_SLOTS;
    for (uint32_t attempt = 0; attempt < 2048U; attempt++) {
        for (uint32_t s = 0; s < VNET_TX_SLOTS; s++) {
            if ((dev->tx_slot_in_use & (1U << s)) == 0) {
                slot = s;
                break;
            }
        }
        if (slot < VNET_TX_SLOTS) break;
        if ((attempt & 0x3FU) == 0x3FU) sys_yield();
        virtio_net_reclaim_tx(dev);
    }
    if (slot >= VNET_TX_SLOTS) return -1;

    VringDescriptor* descriptors = (VringDescriptor*)(
        dev->dma + VNET_TX_DESC_OFFSET);
    VringAvailable* available = (VringAvailable*)(
        dev->dma + VNET_TX_AVAIL_OFFSET);
    uint32_t header_bytes = virtio_net_header_bytes(dev);
    uint32_t slot_offset = VNET_TX_DATA_OFFSET + slot * VNET_TX_SLOT_BYTES;
    uint8_t* packet = dev->dma + slot_offset;
    for (uint32_t i = 0; i < header_bytes; i++) packet[i] = 0;
    memcpy(packet + header_bytes, frame, length);
    uint16_t desc_head = (uint16_t)(slot * 2U);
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
    dev->tx_slot_in_use |= (1U << slot);
    available->ring[dev->tx_available % VNET_QUEUE_SIZE] = desc_head;
    neva_memory_barrier();
    dev->tx_available++;
    available->index = dev->tx_available;
    neva_memory_barrier();
    net_dma_sync(dev, DMA_BUFFER_RPC_SYNC_FOR_DEVICE, slot_offset,
                 header_bytes + length);
    net_dma_sync(dev, DMA_BUFFER_RPC_SYNC_FOR_DEVICE,
                 VNET_TX_DESC_OFFSET + desc_head * sizeof(VringDescriptor),
                 2U * sizeof(VringDescriptor));
    net_dma_sync(dev, DMA_BUFFER_RPC_SYNC_FOR_DEVICE, VNET_TX_AVAIL_OFFSET,
                 sizeof(VringAvailable));
    reg_write(dev, VIRTIO_MMIO_QUEUE_NOTIFY, 1);
    return 0;
}

static int virtio_net_rx_poll(void* ctx, uint8_t* frame_buf, uint32_t max_len,
                              uint32_t* out_len) {
    VirtioNetDevice* dev = (VirtioNetDevice*)ctx;
    if (!dev || !frame_buf || !out_len) return -1;
    VringUsed* used = (VringUsed*)(dev->dma + VNET_RX_USED_OFFSET);
    VringAvailable* available = (VringAvailable*)(
        dev->dma + VNET_RX_AVAIL_OFFSET);
    net_dma_sync(dev, DMA_BUFFER_RPC_SYNC_FOR_CPU, VNET_RX_USED_OFFSET,
                 sizeof(VringUsed));
    neva_memory_barrier();
    while (dev->rx_used != used->index) {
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
        available->ring[available->index % VNET_QUEUE_SIZE] =
            (uint16_t)descriptor;
        neva_memory_barrier();
        available->index++;
        neva_memory_barrier();
        net_dma_sync(dev, DMA_BUFFER_RPC_SYNC_FOR_DEVICE, VNET_RX_AVAIL_OFFSET,
                     sizeof(VringAvailable));
        if (copied) return 1;
    }
    return 0;
}

static void virtio_net_rx_notify(void* ctx) {
    VirtioNetDevice* dev = (VirtioNetDevice*)ctx;
    if (dev) reg_write(dev, VIRTIO_MMIO_QUEUE_NOTIFY, 0);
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
            uint32_t ev = __atomic_load_n(&dev->client_event, __ATOMIC_ACQUIRE);
            if (ev != 0) (void)sys_event_signal(ev, 1);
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
    uint32_t interrupt = reg_read(dev, VIRTIO_MMIO_INTERRUPT_STATUS);
    if (interrupt) reg_write(dev, VIRTIO_MMIO_INTERRUPT_ACK, interrupt);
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

static const NevaNetHwOps g_virtio_net_ops = {
    .query_info = virtio_net_query_info,
    .tx_frame = virtio_net_tx_frame,
    .rx_poll = virtio_net_rx_poll,
    .service_irq = virtio_net_service_irq,
    .rx_notify = virtio_net_rx_notify,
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
