#include "libneva.h"

#include "device_abi.h"
#include "device_service.h"

#define INITD_CONTROL_READY 1U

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
#define NETD_QUEUE_SIZE 16U
#define NETD_DMA_BYTES 65536U
#define NETD_RX_DESC_OFFSET 0U
#define NETD_RX_AVAIL_OFFSET 256U
#define NETD_RX_USED_OFFSET 4096U
#define NETD_RX_DATA_OFFSET 8192U
#define NETD_RX_SLOT_BYTES 1536U
#define NETD_TX_DESC_OFFSET 32768U
#define NETD_TX_AVAIL_OFFSET 33024U
#define NETD_TX_USED_OFFSET 36864U
#define NETD_TX_DATA_OFFSET 40960U
#define NETD_VIRTIO_HEADER_BYTES 10U

typedef struct {
    uint64_t address;
    uint32_t length;
    uint16_t flags;
    uint16_t next;
} VringDescriptor;

typedef struct {
    uint16_t flags;
    uint16_t index;
    uint16_t ring[NETD_QUEUE_SIZE];
    uint16_t used_event;
} VringAvailable;

typedef struct {
    uint32_t id;
    uint32_t length;
} VringUsedElement;

typedef struct {
    uint16_t flags;
    uint16_t index;
    VringUsedElement ring[NETD_QUEUE_SIZE];
    uint16_t available_event;
} VringUsed;

typedef struct {
    volatile uint32_t* registers;
    uint8_t* dma;
    uint64_t dma_address;
    uint32_t device_handle;
    uint32_t irq_handle;
    uint32_t irq_event;
    uint32_t irq_generation;
    uint32_t reset_generation;
    uint32_t version;
    uint16_t rx_used;
    uint16_t tx_available;
    uint16_t tx_used;
    uint64_t irq_count;
    uint8_t mac[6];
    uint8_t link_up;
} NetDevice;

typedef struct {
    uint8_t active;
    uint32_t owner_pid;
    uint32_t ring_handle;
    uint32_t event_handle;
    uint32_t generation;
    NevaPacketRingHeaderV1* ring;
} NetClient;

static NetDevice g_device;
static NetClient g_client;
static uint64_t g_tx_packets;
static uint64_t g_rx_packets;
static uint64_t g_rejected_packets;
static uint32_t g_ring_generation;

static inline uint32_t virtio_net_header_bytes(void) {
    return g_device.version == 2U ? 12U : NETD_VIRTIO_HEADER_BYTES;
}

static inline void memory_barrier(void) {
    __asm__ volatile("dmb ish" ::: "memory");
}

static inline uint32_t reg_read(uint32_t offset) {
    return g_device.registers[offset / sizeof(uint32_t)];
}

static inline void reg_write(uint32_t offset, uint32_t value) {
    g_device.registers[offset / sizeof(uint32_t)] = value;
}

static uint32_t startup_handle(const char* name, uint32_t type) {
    NevaStartupHandleV1 record;
    if (neva_startup_find(name, &record) != NEVA_STATUS_OK
        || (type != 0 && record.object_type != type)) {
        return NEVA_INVALID_HANDLE;
    }
    return record.handle;
}

static int notify_ready(void) {
    uint32_t control = startup_handle("control", NEVA_OBJECT_TYPE_REMOTE_OBJECT);
    const NevaStartupInfoV1* startup =
        (const NevaStartupInfoV1*)(uintptr_t)USER_STARTUP_INFO_BASE;
    if (!control) return 0;
    NevaServiceResult result = sys_service_call(
        control, INITD_CONTROL_READY, startup->unit_id,
        startup->instance_generation, 0, 0, NEVA_DEADLINE_INFINITE);
    return result.status == NEVA_STATUS_OK;
}

static int fail(const char* stage) {
    neva_print("B7_NETD: stage=");
    neva_println(stage);
    return -1;
}

static int open_network_device(void) {
    uint32_t catalog = startup_handle(
        "devices", NEVA_OBJECT_TYPE_DEVICE_CATALOG);
    if (!catalog) return fail("catalog");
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
        return fail("catalog-query");
    }
    listing.header.expected_generation = info.generation;
    if ((NevaStatus)(int64_t)sys_rpc(
            catalog, DEVICE_CATALOG_RPC_LIST,
            (uint64_t)(uintptr_t)&listing, sizeof(listing)) != NEVA_STATUS_OK) {
        return fail("catalog-list");
    }
    int selected = -1;
    for (uint16_t i = 0; i < listing.header.entry_count; i++) {
        if (listing.entries[i].device_class == NEVA_DEVICE_NETWORK) {
            selected = i;
            break;
        }
    }
    if (selected < 0) return 1;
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
    if (device <= 0 || device > UINT32_MAX) return fail("device-open");
    g_device.device_handle = (uint32_t)device;
    NevaDeviceInfoV1 device_info;
    if ((NevaStatus)(int64_t)sys_rpc(
            g_device.device_handle, DEVICE_RPC_QUERY,
            (uint64_t)(uintptr_t)&device_info, sizeof(device_info))
            != NEVA_STATUS_OK
        || device_info.device_class != NEVA_DEVICE_NETWORK
        || device_info.irq_count != 1 || device_info.mmio_count != 1) {
        return fail("device-query");
    }
    g_device.reset_generation = device_info.reset_generation;

    NevaDeviceResourceOpenV1 resource = {
        .magic = NEVA_DEVICE_RESOURCE_OPEN_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(resource),
        .expected_reset_generation = device_info.reset_generation,
        .requested_rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
            | HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_ADMIN,
    };
    int64_t irq = (int64_t)sys_rpc(
        g_device.device_handle, DEVICE_RPC_OPEN_IRQ,
        (uint64_t)(uintptr_t)&resource, sizeof(resource));
    if (irq <= 0 || irq > UINT32_MAX) return fail("irq-open");
    g_device.irq_handle = (uint32_t)irq;
    NevaIrqInfoV1 irq_info;
    if ((NevaStatus)(int64_t)sys_rpc(
            g_device.irq_handle, IRQ_RPC_QUERY,
            (uint64_t)(uintptr_t)&irq_info, sizeof(irq_info))
            != NEVA_STATUS_OK) {
        return fail("irq-query");
    }
    int64_t event = sys_event_create(0, 1);
    if (event <= 0 || event > UINT32_MAX) return fail("irq-event");
    g_device.irq_event = (uint32_t)event;
    NevaIrqBindV1 bind = {
        .magic = NEVA_IRQ_BIND_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(bind),
        .event_handle = g_device.irq_event,
        .expected_generation = irq_info.generation,
        .flags = NEVA_IRQ_FLAG_MASK_ON_DELIVERY,
    };
    int64_t generation = (int64_t)sys_rpc(
        g_device.irq_handle, IRQ_RPC_BIND_EVENT,
        (uint64_t)(uintptr_t)&bind, sizeof(bind));
    if (generation <= 0 || generation > UINT32_MAX) return fail("irq-bind");
    g_device.irq_generation = (uint32_t)generation;

    resource.requested_rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
        | HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT;
    int64_t mmio = (int64_t)sys_rpc(
        g_device.device_handle, DEVICE_RPC_OPEN_MMIO,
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
    if (mapped <= 0) return fail("mmio-map");
    g_device.registers = (volatile uint32_t*)(uintptr_t)mapped;

    NevaDmaDomainCreateV1 create = {
        .magic = NEVA_DMA_DOMAIN_CREATE_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(create),
        .mode_ceiling = NEVA_DMA_BOUNCE,
        .maximum_buffers = 1,
        .maximum_bytes = NETD_DMA_BYTES,
    };
    int64_t domain = (int64_t)sys_rpc(
        g_device.device_handle, DEVICE_RPC_OPEN_DMA_DOMAIN,
        (uint64_t)(uintptr_t)&create, sizeof(create));
    NevaDmaAllocateV1 allocate = {
        .magic = NEVA_DMA_ALLOC_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(allocate),
        .byte_length = NETD_DMA_BYTES,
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
        return fail("dma-allocate");
    }
    int64_t dma = (int64_t)sys_rpc(
        (uint32_t)buffer, DMA_BUFFER_RPC_MAP_CPU, 0, 0);
    if (dma <= 0) return fail("dma-map");
    g_device.dma = (uint8_t*)(uintptr_t)dma;
    g_device.dma_address = buffer_info.device_address;
    return 0;
}

static uint64_t read_features(void) {
    reg_write(VIRTIO_MMIO_DEVICE_FEATURES_SEL, 0);
    uint64_t features = reg_read(VIRTIO_MMIO_DEVICE_FEATURES);
    if (g_device.version == 2) {
        reg_write(VIRTIO_MMIO_DEVICE_FEATURES_SEL, 1);
        features |= (uint64_t)reg_read(VIRTIO_MMIO_DEVICE_FEATURES) << 32;
    }
    return features;
}

static int setup_queue(uint32_t queue, uint32_t descriptor_offset,
                       uint32_t available_offset, uint32_t used_offset) {
    reg_write(VIRTIO_MMIO_QUEUE_SEL, queue);
    if (reg_read(VIRTIO_MMIO_QUEUE_NUM_MAX) < NETD_QUEUE_SIZE) return -1;
    reg_write(VIRTIO_MMIO_QUEUE_NUM, NETD_QUEUE_SIZE);
    uint64_t descriptor = g_device.dma_address + descriptor_offset;
    uint64_t available = g_device.dma_address + available_offset;
    uint64_t used = g_device.dma_address + used_offset;
    if (g_device.version == 1) {
        if ((descriptor & 4095U) != 0 || (descriptor >> 12) > UINT32_MAX) {
            return -1;
        }
        reg_write(VIRTIO_MMIO_GUEST_PAGE_SIZE, 4096);
        reg_write(VIRTIO_MMIO_QUEUE_ALIGN, 4096);
        reg_write(VIRTIO_MMIO_QUEUE_PFN, (uint32_t)(descriptor >> 12));
    } else {
        reg_write(VIRTIO_MMIO_QUEUE_DESC_LOW, (uint32_t)descriptor);
        reg_write(VIRTIO_MMIO_QUEUE_DESC_HIGH, (uint32_t)(descriptor >> 32));
        reg_write(VIRTIO_MMIO_QUEUE_AVAIL_LOW, (uint32_t)available);
        reg_write(VIRTIO_MMIO_QUEUE_AVAIL_HIGH, (uint32_t)(available >> 32));
        reg_write(VIRTIO_MMIO_QUEUE_USED_LOW, (uint32_t)used);
        reg_write(VIRTIO_MMIO_QUEUE_USED_HIGH, (uint32_t)(used >> 32));
        reg_write(VIRTIO_MMIO_QUEUE_READY, 1);
    }
    return 0;
}

static int setup_device(void) {
    if (reg_read(VIRTIO_MMIO_MAGIC_VALUE) != VIRTIO_MAGIC
        || reg_read(VIRTIO_MMIO_DEVICE_ID) != VIRTIO_DEVICE_NETWORK) {
        return fail("virtio-identity");
    }
    g_device.version = reg_read(VIRTIO_MMIO_VERSION);
    if (g_device.version != 1 && g_device.version != 2) {
        return fail("virtio-version");
    }
    reg_write(VIRTIO_MMIO_STATUS, 0);
    memory_barrier();
    for (uint32_t spin = 0; spin < 1000000U
                            && reg_read(VIRTIO_MMIO_STATUS) != 0; spin++) {
        if ((spin & 0xFFFFU) == 0) sys_yield();
    }
    if (reg_read(VIRTIO_MMIO_STATUS) != 0) return fail("virtio-reset");
    uint32_t status = VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER;
    reg_write(VIRTIO_MMIO_STATUS, status);
    uint64_t offered = read_features();
    if (g_device.version == 2 && (offered & VIRTIO_F_VERSION_1) == 0) {
        return fail("virtio-modern");
    }
    uint64_t accepted = offered & (VIRTIO_NET_F_MAC | VIRTIO_NET_F_STATUS);
    if (g_device.version == 2) accepted |= VIRTIO_F_VERSION_1;
    reg_write(VIRTIO_MMIO_DRIVER_FEATURES_SEL, 0);
    reg_write(VIRTIO_MMIO_DRIVER_FEATURES, (uint32_t)accepted);
    if (g_device.version == 2) {
        reg_write(VIRTIO_MMIO_DRIVER_FEATURES_SEL, 1);
        reg_write(VIRTIO_MMIO_DRIVER_FEATURES, (uint32_t)(accepted >> 32));
        status |= VIRTIO_STATUS_FEATURES_OK;
        reg_write(VIRTIO_MMIO_STATUS, status);
        if ((reg_read(VIRTIO_MMIO_STATUS) & VIRTIO_STATUS_FEATURES_OK) == 0) {
            reg_write(VIRTIO_MMIO_STATUS, status | VIRTIO_STATUS_FAILED);
            return fail("virtio-features");
        }
    }
    if (setup_queue(0, NETD_RX_DESC_OFFSET, NETD_RX_AVAIL_OFFSET,
                    NETD_RX_USED_OFFSET) < 0
        || setup_queue(1, NETD_TX_DESC_OFFSET, NETD_TX_AVAIL_OFFSET,
                       NETD_TX_USED_OFFSET) < 0) {
        return fail("virtio-queues");
    }
    VringDescriptor* descriptors = (VringDescriptor*)(
        g_device.dma + NETD_RX_DESC_OFFSET);
    VringAvailable* available = (VringAvailable*)(
        g_device.dma + NETD_RX_AVAIL_OFFSET);
    for (uint32_t i = 0; i < NETD_QUEUE_SIZE; i++) {
        descriptors[i] = (VringDescriptor){
            .address = g_device.dma_address + NETD_RX_DATA_OFFSET
                + i * NETD_RX_SLOT_BYTES,
            .length = NETD_RX_SLOT_BYTES,
            .flags = VRING_DESC_F_WRITE,
        };
        available->ring[i] = (uint16_t)i;
    }
    available->index = NETD_QUEUE_SIZE;
    memory_barrier();
    status |= VIRTIO_STATUS_DRIVER_OK;
    reg_write(VIRTIO_MMIO_STATUS, status);
    reg_write(VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    uint32_t mac_low = reg_read(VIRTIO_MMIO_CONFIG);
    uint32_t mac_high = reg_read(VIRTIO_MMIO_CONFIG + 4);
    g_device.mac[0] = (uint8_t)mac_low;
    g_device.mac[1] = (uint8_t)(mac_low >> 8);
    g_device.mac[2] = (uint8_t)(mac_low >> 16);
    g_device.mac[3] = (uint8_t)(mac_low >> 24);
    g_device.mac[4] = (uint8_t)mac_high;
    g_device.mac[5] = (uint8_t)(mac_high >> 8);
    g_device.link_up = (accepted & VIRTIO_NET_F_STATUS) != 0
        ? (uint8_t)((mac_high >> 16) & 1U) : 1U;
    return 0;
}

static NevaPacketDescriptorV1* tx_descriptors(void) {
    return (NevaPacketDescriptorV1*)((uint8_t*)g_client.ring
                                    + sizeof(*g_client.ring));
}

static NevaPacketDescriptorV1* rx_descriptors(void) {
    return tx_descriptors() + NEVA_PACKET_RING_DEPTH;
}

static int ring_valid(void) {
    NevaPacketRingHeaderV1* ring = g_client.ring;
    return ring && ring->magic == NEVA_PACKET_RING_MAGIC
        && ring->version == NEVA_DEVICE_SERVICE_ABI_VERSION
        && ring->header_size == sizeof(*ring)
        && ring->descriptor_size == sizeof(NevaPacketDescriptorV1)
        && ring->queue_depth == NEVA_PACKET_RING_DEPTH
        && ring->generation == g_client.generation
        && ring->flags == 0 && ring->reserved0 == 0
        && ring->reserved[0] == 0 && ring->reserved[1] == 0
        && ring->tx_producer - ring->tx_consumer <= NEVA_PACKET_RING_DEPTH
        && ring->rx_producer - ring->rx_consumer <= NEVA_PACKET_RING_DEPTH;
}

static int tx_one(const uint8_t* frame, uint32_t length) {
    if (!frame || length == 0 || length > NEVA_PACKET_BYTES_MAX) return -1;
    VringDescriptor* descriptors = (VringDescriptor*)(
        g_device.dma + NETD_TX_DESC_OFFSET);
    VringAvailable* available = (VringAvailable*)(
        g_device.dma + NETD_TX_AVAIL_OFFSET);
    VringUsed* used = (VringUsed*)(g_device.dma + NETD_TX_USED_OFFSET);
    uint32_t header_bytes = virtio_net_header_bytes();
    uint8_t* packet = g_device.dma + NETD_TX_DATA_OFFSET;
    for (uint32_t i = 0; i < header_bytes; i++) packet[i] = 0;
    memcpy(packet + header_bytes, frame, length);
    descriptors[0] = (VringDescriptor){
        .address = g_device.dma_address + NETD_TX_DATA_OFFSET,
        .length = header_bytes,
        .flags = VRING_DESC_F_NEXT,
        .next = 1,
    };
    descriptors[1] = (VringDescriptor){
        .address = g_device.dma_address + NETD_TX_DATA_OFFSET
            + header_bytes,
        .length = length,
    };
    available->ring[g_device.tx_available % NETD_QUEUE_SIZE] = 0;
    memory_barrier();
    g_device.tx_available++;
    available->index = g_device.tx_available;
    memory_barrier();
    reg_write(VIRTIO_MMIO_QUEUE_NOTIFY, 1);
    for (uint32_t spin = 0; spin < 1000000U; spin++) {
        memory_barrier();
        if (used->index != g_device.tx_used) {
            g_device.tx_used = used->index;
            return 0;
        }
        if ((spin & 0xFFFFU) == 0) sys_yield();
    }
    return -1;
}

static NevaStatus process_tx(void) {
    if (!g_client.active || !ring_valid()) {
        g_rejected_packets++;
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaPacketRingHeaderV1* ring = g_client.ring;
    NevaPacketDescriptorV1* descriptors = tx_descriptors();
    NevaStatus status = NEVA_STATUS_OK;
    while (ring->tx_consumer != ring->tx_producer) {
        uint32_t slot = ring->tx_consumer % NEVA_PACKET_RING_DEPTH;
        NevaPacketDescriptorV1 snapshot = descriptors[slot];
        uint32_t expected = neva_packet_tx_data_offset(slot);
        int valid = snapshot.packet_id != 0
            && snapshot.length != 0
            && snapshot.length <= NEVA_PACKET_BYTES_MAX
            && snapshot.flags == NEVA_PACKET_FLAG_TX
            && snapshot.data_offset == expected && snapshot.reserved0 == 0
            && snapshot.reserved1 == 0;
        int result = valid ? tx_one((uint8_t*)ring + expected,
                                    snapshot.length) : -1;
        descriptors[slot].status = result == 0
            ? NEVA_STATUS_OK : NEVA_STATUS_INVALID_ARGUMENT;
        descriptors[slot].completion_generation++;
        if (result == 0) g_tx_packets++;
        else {
            g_rejected_packets++;
            status = NEVA_STATUS_INVALID_ARGUMENT;
        }
        memory_barrier();
        ring->tx_consumer++;
    }
    return status;
}

static void service_irq(void) {
    if (!g_device.irq_handle
        || sys_event_wait(g_device.irq_event, 0, WAIT_NOHANG)
               != NEVA_STATUS_OK) {
        return;
    }
    uint32_t interrupt = reg_read(VIRTIO_MMIO_INTERRUPT_STATUS);
    if (interrupt) reg_write(VIRTIO_MMIO_INTERRUPT_ACK, interrupt);
    g_device.irq_count++;
    NevaIrqCompleteV1 complete = {
        .magic = NEVA_IRQ_COMPLETE_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(complete),
        .expected_generation = g_device.irq_generation,
        .observed_count = g_device.irq_count,
    };
    (void)sys_rpc(g_device.irq_handle, IRQ_RPC_COMPLETE,
                  (uint64_t)(uintptr_t)&complete, sizeof(complete));
}

static void process_rx(void) {
    VringUsed* used = (VringUsed*)(g_device.dma + NETD_RX_USED_OFFSET);
    VringAvailable* available = (VringAvailable*)(
        g_device.dma + NETD_RX_AVAIL_OFFSET);
    while (g_device.rx_used != used->index) {
        VringUsedElement element =
            used->ring[g_device.rx_used % NETD_QUEUE_SIZE];
        uint32_t descriptor = element.id;
        if (descriptor >= NETD_QUEUE_SIZE) {
            g_rejected_packets++;
            g_device.rx_used++;
            continue;
        }
        uint32_t header_bytes = virtio_net_header_bytes();
        uint8_t* packet = g_device.dma + NETD_RX_DATA_OFFSET
            + descriptor * NETD_RX_SLOT_BYTES;
        uint32_t length = element.length > header_bytes
            ? element.length - header_bytes : 0;
        if (g_client.active && ring_valid() && length != 0
            && length <= NEVA_PACKET_BYTES_MAX
            && g_client.ring->rx_producer - g_client.ring->rx_consumer
                   < NEVA_PACKET_RING_DEPTH) {
            uint32_t slot = g_client.ring->rx_producer
                % NEVA_PACKET_RING_DEPTH;
            uint32_t offset = neva_packet_rx_data_offset(slot);
            memcpy((uint8_t*)g_client.ring + offset,
                   packet + header_bytes, length);
            rx_descriptors()[slot] = (NevaPacketDescriptorV1){
                .packet_id = (uint32_t)(g_rx_packets + 1U),
                .length = (uint16_t)length,
                .flags = NEVA_PACKET_FLAG_RX,
                .data_offset = offset,
                .status = NEVA_STATUS_OK,
                .completion_generation =
                    rx_descriptors()[slot].completion_generation + 1U,
            };
            memory_barrier();
            g_client.ring->rx_producer++;
            g_rx_packets++;
            (void)sys_event_signal(g_client.event_handle, 1);
        } else if (length != 0) {
            g_rejected_packets++;
        }
        available->ring[available->index % NETD_QUEUE_SIZE] =
            (uint16_t)descriptor;
        memory_barrier();
        available->index++;
        g_device.rx_used++;
    }
    memory_barrier();
    reg_write(VIRTIO_MMIO_QUEUE_NOTIFY, 0);
}

static void close_client(void) {
    if (g_client.ring) (void)sys_shm_unmap(g_client.ring_handle);
    if (g_client.ring_handle) (void)sys_handle_close(g_client.ring_handle);
    if (g_client.event_handle) (void)sys_handle_close(g_client.event_handle);
    g_client = (NetClient){ 0 };
}

static NevaStatus open_ring(const NevaServiceInvocation* call) {
    if (!call || call->payload_length != sizeof(NevaPacketRingOpenV1)
        || !call->handle || !call->second_handle) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaPacketRingOpenV1* open =
        (NevaPacketRingOpenV1*)(uintptr_t)call->arg0;
    if (open->magic != NEVA_PACKET_RING_OPEN_MAGIC
        || open->version != NEVA_DEVICE_SERVICE_ABI_VERSION
        || open->size != sizeof(*open)
        || open->ring_handle == 0 || open->event_handle == 0
        || open->queue_depth != NEVA_PACKET_RING_DEPTH
        || open->maximum_packet_bytes != NEVA_PACKET_BYTES_MAX
        || open->expected_generation != g_device.reset_generation
        || open->flags != 0 || open->reserved[0] != 0
        || open->reserved[1] != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    close_client();
    g_ring_generation++;
    if (g_ring_generation == 0) g_ring_generation++;
    uint32_t ring_handle = sys_handle_dup(
        call->handle, HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE);
    uint32_t event_handle = sys_handle_dup(
        call->second_handle, HANDLE_RIGHT_WRITE);
    void* mapping = ring_handle ? sys_shm_map(ring_handle) : NULL;
    if (!ring_handle || !event_handle || !mapping || mapping == (void*)-1) {
        if (mapping && mapping != (void*)-1) (void)sys_shm_unmap(ring_handle);
        if (ring_handle) (void)sys_handle_close(ring_handle);
        if (event_handle) (void)sys_handle_close(event_handle);
        return NEVA_STATUS_BAD_HANDLE;
    }
    g_client = (NetClient){
        .active = 1,
        .owner_pid = call->caller_pid,
        .ring_handle = ring_handle,
        .event_handle = event_handle,
        .generation = g_ring_generation,
        .ring = (NevaPacketRingHeaderV1*)mapping,
    };
    memset(mapping, 0, NEVA_PACKET_RING_BYTES);
    *g_client.ring = (NevaPacketRingHeaderV1){
        .magic = NEVA_PACKET_RING_MAGIC,
        .version = NEVA_DEVICE_SERVICE_ABI_VERSION,
        .header_size = sizeof(NevaPacketRingHeaderV1),
        .descriptor_size = sizeof(NevaPacketDescriptorV1),
        .queue_depth = NEVA_PACKET_RING_DEPTH,
        .generation = g_client.generation,
        .driver_epoch = g_device.reset_generation,
    };
    return NEVA_STATUS_OK;
}

static NevaStatus serve_call(const NevaServiceInvocation* call) {
    if (!call || call->object_type != NEVA_OBJECT_TYPE_REMOTE_OBJECT
        || call->interface_id != NEVA_NET_DRIVER_INTERFACE_ID) {
        return NEVA_STATUS_BAD_HANDLE;
    }
    if (call->method == NET_DRIVER_RPC_QUERY
        && call->payload_length == sizeof(NevaNetDriverInfoV1)) {
        NevaNetDriverInfoV1* info =
            (NevaNetDriverInfoV1*)(uintptr_t)call->arg0;
        *info = (NevaNetDriverInfoV1){
            .magic = NEVA_NET_DRIVER_INFO_MAGIC,
            .version = NEVA_DEVICE_SERVICE_ABI_VERSION,
            .size = sizeof(*info),
            .generation = g_client.generation,
            .reset_generation = g_device.reset_generation,
            .flags = NEVA_PACKET_FLAGS_MASK,
            .maximum_packet_bytes = NEVA_PACKET_BYTES_MAX,
            .link_up = g_device.link_up,
            .tx_packets = g_tx_packets,
            .rx_packets = g_rx_packets,
            .rejected_packets = g_rejected_packets,
        };
        memcpy(info->mac, g_device.mac, sizeof(info->mac));
        return NEVA_STATUS_OK;
    }
    if (call->method == NET_DRIVER_RPC_OPEN_RING) return open_ring(call);
    if (call->method == NET_DRIVER_RPC_KICK && call->payload_length == 0) {
        NevaStatus status = process_tx();
        process_rx();
        return status;
    }
    if (call->method == NET_DRIVER_RPC_CLOSE && call->payload_length == 0) {
        close_client();
        return NEVA_STATUS_OK;
    }
    return NEVA_STATUS_NOT_SUPPORTED;
}

void main(void) {
    int opened = open_network_device();
    if (opened > 0) {
        neva_println("B7_NETD: headless ready");
        uint32_t headless_binding = neva_activation_bind();
        if (!headless_binding || !notify_ready()) sys_exit(1);
        while (1) {
            NevaServiceInvocation call = sys_service_recv(
                headless_binding, NEVA_DEADLINE_INFINITE);
            if (call.status != NEVA_STATUS_OK) sys_exit(1);
            (void)sys_service_reply(
                headless_binding, call.invocation,
                (uint64_t)(int64_t)NEVA_STATUS_NOT_FOUND, 0);
        }
    }
    if (opened < 0 || setup_device() < 0) sys_exit(1);
    uint32_t binding = neva_activation_bind();
    if (!binding || !notify_ready()) sys_exit(1);
    neva_println("B7_EL0_NET_DRIVER: ready PASS");
    while (1) {
        service_irq();
        process_rx();
        uint64_t now = sys_rpc(
            startup_handle("system", 0), SYSTEM_RPC_UPTIME, 0, 0);
        NevaServiceInvocation call = sys_service_recv(
            binding, (now + 1U) * 1000000ULL);
        if (call.status == NEVA_STATUS_WOULD_BLOCK
            || call.status == NEVA_STATUS_TIMED_OUT) {
            continue;
        }
        if (call.status != NEVA_STATUS_OK) sys_exit(1);
        NevaStatus status = serve_call(&call);
        if (sys_service_reply(binding, call.invocation,
                              (uint64_t)(int64_t)status, 0)
            != NEVA_STATUS_OK) {
            sys_exit(1);
        }
    }
}
