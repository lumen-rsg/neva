#include "libneva.h"

#include "block_port/block_port.h"
#include "device_abi.h"

#define VIRTIO_MAGIC 0x74726976U
#define VIRTIO_DEVICE_BLOCK 2U
#define VIRTIO_STATUS_ACKNOWLEDGE 1U
#define VIRTIO_STATUS_DRIVER 2U
#define VIRTIO_STATUS_DRIVER_OK 4U
#define VIRTIO_STATUS_FEATURES_OK 8U
#define VIRTIO_STATUS_FAILED 128U
#define VIRTIO_F_VERSION_1 (1ULL << 32)
#define VIRTIO_BLK_F_FLUSH (1ULL << 9)
#define VIRTIO_BLK_F_DISCARD (1ULL << 13)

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
#define VBLK_QUEUE_SIZE 8U
#define VBLK_MAX_SECTORS 128U
#define VBLK_DATA_MAX_BYTES (VBLK_MAX_SECTORS * 512U)
#define VBLK_DMA_BYTES 81920U
#define VBLK_USED_OFFSET 4096U
#define VBLK_REQUEST_OFFSET 8192U
#define VBLK_DATA_OFFSET (VBLK_REQUEST_OFFSET + 16U)
#define VBLK_STATUS_OFFSET (VBLK_DATA_OFFSET + VBLK_DATA_MAX_BYTES)
#define VIRTIO_BLK_T_IN 0U
#define VIRTIO_BLK_T_OUT 1U
#define VIRTIO_BLK_T_FLUSH 4U
#define VIRTIO_BLK_T_DISCARD 11U
#define VIRTIO_BLK_S_OK 0U

typedef struct {
    uint64_t address;
    uint32_t length;
    uint16_t flags;
    uint16_t next;
} VringDescriptor;

typedef struct {
    uint16_t flags;
    uint16_t index;
    uint16_t ring[VBLK_QUEUE_SIZE];
    uint16_t used_event;
} VringAvailable;

typedef struct {
    uint32_t id;
    uint32_t length;
} VringUsedElement;

typedef struct {
    uint16_t flags;
    uint16_t index;
    VringUsedElement ring[VBLK_QUEUE_SIZE];
    uint16_t available_event;
} VringUsed;

typedef struct {
    uint32_t type;
    uint32_t reserved;
    uint64_t sector;
} VirtioBlockRequest;

typedef struct {
    uint64_t sector;
    uint32_t num_sectors;
    uint32_t flags;
} VirtioBlockDiscardSegment;

typedef struct {
    volatile uint32_t* registers;
    uint8_t* dma;
    uint64_t dma_address;
    uint32_t dma_handle;
    uint32_t dma_sync_generation;
    uint64_t sector_count;
    uint16_t available_index;
    uint16_t used_index;
    uint32_t version;
    uint32_t device_handle;
    uint32_t irq_handle;
    uint32_t irq_event;
    uint32_t irq_generation;
    uint32_t reset_generation;
    uint32_t system_handle;
    uint64_t counter_freq;
    uint64_t irq_observed_count;
    uint8_t flush_supported;
    uint8_t discard_supported;
} VirtioBlkDevice;

static VirtioBlkDevice g_dev;

static uint32_t startup_handle(const char* name, uint32_t type) {
    NevaStartupHandleV1 record;
    if (neva_startup_find(name, &record) != NEVA_STATUS_OK
        || (type != 0 && record.object_type != type)) {
        return NEVA_INVALID_HANDLE;
    }
    return record.handle;
}

static int fail_stage(const char* stage) {
    neva_log_kv(NEVA_LOG_ERR, "DRV_VIRTIO_BLK: stage=", stage);
    return -1;
}

static size_t blk_append_str(char* buf, size_t cap, size_t pos, const char* s) {
    for (size_t i = 0; s[i] && pos + 1U < cap; i++) buf[pos++] = s[i];
    return pos;
}

static size_t blk_append_i64(char* buf, size_t cap, size_t pos, int64_t val) {
    if (val < 0 && pos + 1U < cap) {
        buf[pos++] = '-';
        uint64_t mag = (uint64_t)(-(val + 1)) + 1U;
        char num[24];
        int_to_str_buf(mag, num, (int)sizeof(num));
        return blk_append_str(buf, cap, pos, num);
    }
    char num[24];
    int_to_str_buf((uint64_t)val, num, (int)sizeof(num));
    return blk_append_str(buf, cap, pos, num);
}

static void log_blk_err_sector(const char* label, int64_t code,
                               const char* obs_key, int64_t obs_val,
                               uint64_t sector) {
    char msg[128];
    size_t pos = 0;
    pos = blk_append_str(msg, sizeof(msg), pos, label);
    pos = blk_append_i64(msg, sizeof(msg), pos, code);
    if (obs_key) {
        pos = blk_append_str(msg, sizeof(msg), pos, obs_key);
        pos = blk_append_i64(msg, sizeof(msg), pos, obs_val);
    }
    pos = blk_append_str(msg, sizeof(msg), pos, " sector=");
    pos = blk_append_i64(msg, sizeof(msg), pos, (int64_t)sector);
    msg[pos] = '\0';
    neva_log_err(msg);
}

static uint32_t reg_read(const VirtioBlkDevice* dev, uint32_t offset) {
    return dev->registers[offset / sizeof(uint32_t)];
}

static void reg_write(VirtioBlkDevice* dev, uint32_t offset, uint32_t value) {
    dev->registers[offset / sizeof(uint32_t)] = value;
}

static uint32_t open_scoped_or_catalog_device(void) {
    uint32_t direct = startup_handle("device", NEVA_OBJECT_TYPE_DEVICE);
    if (direct != NEVA_INVALID_HANDLE) return direct;

    uint32_t catalog = startup_handle(
        "devices", NEVA_OBJECT_TYPE_DEVICE_CATALOG);
    if (!catalog) {
        (void)fail_stage("catalog-handle");
        return NEVA_INVALID_HANDLE;
    }
    NevaDeviceCatalogInfoV1 catalog_info;
    if ((NevaStatus)(int64_t)sys_rpc(
            catalog, DEVICE_CATALOG_RPC_QUERY,
            (uint64_t)(uintptr_t)&catalog_info, sizeof(catalog_info))
            != NEVA_STATUS_OK) {
        (void)fail_stage("catalog-query");
        return NEVA_INVALID_HANDLE;
    }
    struct {
        NevaDeviceCatalogListV1 header;
        NevaDeviceCatalogEntryV1 entries[8];
    } listing = {
        .header = {
            .magic = NEVA_DEVICE_CATALOG_LIST_MAGIC,
            .version = NEVA_DEVICE_ABI_VERSION,
            .size = sizeof(NevaDeviceCatalogListV1),
            .expected_generation = catalog_info.generation,
            .entry_capacity = 8,
        },
    };
    if ((NevaStatus)(int64_t)sys_rpc(
            catalog, DEVICE_CATALOG_RPC_LIST,
            (uint64_t)(uintptr_t)&listing, sizeof(listing)) != NEVA_STATUS_OK) {
        (void)fail_stage("catalog-list");
        return NEVA_INVALID_HANDLE;
    }
    int selected = -1;
    for (uint16_t i = 0; i < listing.header.entry_count; i++) {
        if (listing.entries[i].hardware_id == NEVA_HW_ID_VIRTIO_BLK
            || (listing.entries[i].hardware_id == 0
                && listing.entries[i].device_class == NEVA_DEVICE_BLOCK)) {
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
        .expected_generation = catalog_info.generation,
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

static uint64_t read_features(VirtioBlkDevice* dev) {
    reg_write(dev, VIRTIO_MMIO_DEVICE_FEATURES_SEL, 0);
    uint64_t features = reg_read(dev, VIRTIO_MMIO_DEVICE_FEATURES);
    if (dev->version == 2) {
        reg_write(dev, VIRTIO_MMIO_DEVICE_FEATURES_SEL, 1);
        features |= (uint64_t)reg_read(dev, VIRTIO_MMIO_DEVICE_FEATURES) << 32;
    }
    return features;
}

static int setup_transport(VirtioBlkDevice* dev) {
    if (reg_read(dev, VIRTIO_MMIO_MAGIC_VALUE) != VIRTIO_MAGIC
        || reg_read(dev, VIRTIO_MMIO_DEVICE_ID) != VIRTIO_DEVICE_BLOCK) {
        return fail_stage("virtio-identity");
    }
    dev->version = reg_read(dev, VIRTIO_MMIO_VERSION);
    if (dev->version != 1 && dev->version != 2) {
        return fail_stage("virtio-version");
    }
    reg_write(dev, VIRTIO_MMIO_STATUS, 0);
    neva_memory_barrier();
    uint32_t reset_wait = 0;
    while (reset_wait < 1000000U
           && reg_read(dev, VIRTIO_MMIO_STATUS) != 0) {
        if ((reset_wait & 0xFFFFU) == 0) sys_yield();
        reset_wait++;
    }
    if (reg_read(dev, VIRTIO_MMIO_STATUS) != 0) {
        return fail_stage("virtio-reset");
    }
    uint32_t status = VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER;
    reg_write(dev, VIRTIO_MMIO_STATUS, status);
    uint64_t offered = read_features(dev);
    if (dev->version == 2 && (offered & VIRTIO_F_VERSION_1) == 0) {
        reg_write(dev, VIRTIO_MMIO_STATUS, status | VIRTIO_STATUS_FAILED);
        return fail_stage("virtio-version1-feature");
    }
    uint64_t accepted = offered & (VIRTIO_BLK_F_FLUSH | VIRTIO_BLK_F_DISCARD);
    if (dev->version == 2) accepted |= VIRTIO_F_VERSION_1;
    dev->flush_supported = (accepted & VIRTIO_BLK_F_FLUSH) != 0;
    dev->discard_supported = (accepted & VIRTIO_BLK_F_DISCARD) != 0;
    reg_write(dev, VIRTIO_MMIO_DRIVER_FEATURES_SEL, 0);
    reg_write(dev, VIRTIO_MMIO_DRIVER_FEATURES, (uint32_t)accepted);
    if (dev->version == 2) {
        reg_write(dev, VIRTIO_MMIO_DRIVER_FEATURES_SEL, 1);
        reg_write(dev, VIRTIO_MMIO_DRIVER_FEATURES, (uint32_t)(accepted >> 32));
        status |= VIRTIO_STATUS_FEATURES_OK;
        reg_write(dev, VIRTIO_MMIO_STATUS, status);
        if ((reg_read(dev, VIRTIO_MMIO_STATUS) & VIRTIO_STATUS_FEATURES_OK)
            == 0) {
            return fail_stage("virtio-features-ok");
        }
    }
    reg_write(dev, VIRTIO_MMIO_QUEUE_SEL, 0);
    if (reg_read(dev, VIRTIO_MMIO_QUEUE_NUM_MAX) < VBLK_QUEUE_SIZE) {
        return fail_stage("virtio-queue-max");
    }
    reg_write(dev, VIRTIO_MMIO_QUEUE_NUM, VBLK_QUEUE_SIZE);
    if (dev->version == 1) {
        if ((dev->dma_address >> 12) > UINT32_MAX) {
            return fail_stage("virtio-legacy-address");
        }
        reg_write(dev, VIRTIO_MMIO_GUEST_PAGE_SIZE, 4096);
        reg_write(dev, VIRTIO_MMIO_QUEUE_ALIGN, 4096);
        reg_write(dev, VIRTIO_MMIO_QUEUE_PFN,
                  (uint32_t)(dev->dma_address >> 12));
    } else {
        uint64_t descriptor = dev->dma_address;
        uint64_t available = dev->dma_address
            + VBLK_QUEUE_SIZE * sizeof(VringDescriptor);
        uint64_t used = dev->dma_address + VBLK_USED_OFFSET;
        reg_write(dev, VIRTIO_MMIO_QUEUE_DESC_LOW, (uint32_t)descriptor);
        reg_write(dev, VIRTIO_MMIO_QUEUE_DESC_HIGH, (uint32_t)(descriptor >> 32));
        reg_write(dev, VIRTIO_MMIO_QUEUE_AVAIL_LOW, (uint32_t)available);
        reg_write(dev, VIRTIO_MMIO_QUEUE_AVAIL_HIGH, (uint32_t)(available >> 32));
        reg_write(dev, VIRTIO_MMIO_QUEUE_USED_LOW, (uint32_t)used);
        reg_write(dev, VIRTIO_MMIO_QUEUE_USED_HIGH, (uint32_t)(used >> 32));
        reg_write(dev, VIRTIO_MMIO_QUEUE_READY, 1);
    }
    status |= VIRTIO_STATUS_DRIVER_OK;
    reg_write(dev, VIRTIO_MMIO_STATUS, status);
    neva_memory_barrier();
    uint32_t capacity_low = reg_read(dev, VIRTIO_MMIO_CONFIG);
    uint32_t capacity_high = reg_read(dev, VIRTIO_MMIO_CONFIG + 4);
    dev->sector_count = ((uint64_t)capacity_high << 32) | capacity_low;
    return dev->sector_count ? 0 : fail_stage("virtio-capacity");
}

static int open_device_resources(VirtioBlkDevice* dev) {
    dev->device_handle = open_scoped_or_catalog_device();
    if (!dev->device_handle) return -1;
    dev->system_handle = startup_handle("system", 0);
    dev->counter_freq = dev->system_handle
        ? sys_rpc(dev->system_handle, SYSTEM_RPC_COUNTER_FREQUENCY, 0, 0) : 0;

    NevaDeviceInfoV1 device_info;
    if ((NevaStatus)(int64_t)sys_rpc(
            dev->device_handle, DEVICE_RPC_QUERY,
            (uint64_t)(uintptr_t)&device_info, sizeof(device_info))
            != NEVA_STATUS_OK
        || device_info.device_class != NEVA_DEVICE_BLOCK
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
    int64_t irq_gen = (int64_t)sys_rpc(
        dev->irq_handle, IRQ_RPC_BIND_EVENT,
        (uint64_t)(uintptr_t)&bind, sizeof(bind));
    if (irq_gen <= 0 || irq_gen > UINT32_MAX) return fail_stage("irq-bind");
    dev->irq_generation = (uint32_t)irq_gen;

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

    NevaDmaDomainCreateV1 create_domain = {
        .magic = NEVA_DMA_DOMAIN_CREATE_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(create_domain),
        .mode_ceiling = NEVA_DMA_BOUNCE,
        .maximum_buffers = 4,
        .maximum_bytes = 128U * 1024U,
    };
    int64_t domain = (int64_t)sys_rpc(
        dev->device_handle, DEVICE_RPC_OPEN_DMA_DOMAIN,
        (uint64_t)(uintptr_t)&create_domain, sizeof(create_domain));
    NevaDmaAllocateV1 allocate = {
        .magic = NEVA_DMA_ALLOC_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(allocate),
        .byte_length = VBLK_DMA_BYTES,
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
    return setup_transport(dev);
}

static void blk_dma_sync(VirtioBlkDevice* dev, uint32_t method,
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

static uint64_t virtio_blk_now_ns(const VirtioBlkDevice* dev) {
    if (!dev || !dev->system_handle) return 0;
    if (dev->counter_freq != 0) {
        uint64_t ticks = sys_rpc(
            dev->system_handle, SYSTEM_RPC_COUNTER_TICKS, 0, 0);
        return (ticks / dev->counter_freq) * 1000000000ULL
            + ((ticks % dev->counter_freq) * 1000000000ULL)
                  / dev->counter_freq;
    }
    return sys_rpc(dev->system_handle, SYSTEM_RPC_UPTIME, 0, 0) * 1000000ULL;
}

static int complete_blk_irq(VirtioBlkDevice* dev, uint64_t sector) {
    dev->irq_observed_count++;
    uint32_t interrupt = reg_read(dev, VIRTIO_MMIO_INTERRUPT_STATUS);
    if (interrupt) {
        reg_write(dev, VIRTIO_MMIO_INTERRUPT_ACK, interrupt);
    }
    NevaIrqCompleteV1 complete = {
        .magic = NEVA_IRQ_COMPLETE_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(complete),
        .expected_generation = dev->irq_generation,
        .observed_count = dev->irq_observed_count,
    };
    NevaStatus complete_status = (NevaStatus)(int64_t)sys_rpc(
        dev->irq_handle, IRQ_RPC_COMPLETE,
        (uint64_t)(uintptr_t)&complete, sizeof(complete));
    if (complete_status != NEVA_STATUS_OK) {
        log_blk_err_sector("DRV_VIRTIO_BLK: complete fail=",
                           (int64_t)complete_status, " obs=",
                           (int64_t)dev->irq_observed_count, sector);
        return -1;
    }
    return 0;
}

static int submit_io(VirtioBlkDevice* dev, uint32_t type, uint64_t sector,
                     uint32_t sector_count, void* bytes) {
    if (type != VIRTIO_BLK_T_FLUSH && type != VIRTIO_BLK_T_DISCARD
        && (sector_count == 0 || sector_count > VBLK_MAX_SECTORS || !bytes)) {
        return -1;
    }
    uint32_t byte_len = 0U;
    if (type == VIRTIO_BLK_T_IN || type == VIRTIO_BLK_T_OUT) {
        byte_len = sector_count * 512U;
    } else if (type == VIRTIO_BLK_T_DISCARD) {
        byte_len = sizeof(VirtioBlockDiscardSegment);
    }
    VringDescriptor* descriptors = (VringDescriptor*)dev->dma;
    VringAvailable* available = (VringAvailable*)(
        dev->dma + VBLK_QUEUE_SIZE * sizeof(VringDescriptor));
    VringUsed* used = (VringUsed*)(dev->dma + VBLK_USED_OFFSET);
    VirtioBlockRequest* request = (VirtioBlockRequest*)(
        dev->dma + VBLK_REQUEST_OFFSET);
    uint8_t* data = dev->dma + VBLK_DATA_OFFSET;
    uint8_t* completion = dev->dma + VBLK_STATUS_OFFSET;
    if (type == VIRTIO_BLK_T_OUT) {
        memcpy(data, bytes, byte_len);
    } else if (type == VIRTIO_BLK_T_DISCARD) {
        VirtioBlockDiscardSegment seg = {
            .sector = sector,
            .num_sectors = sector_count,
            .flags = 0,
        };
        memcpy(data, &seg, sizeof(seg));
    }
    request->type = type;
    request->reserved = 0;
    request->sector = (type == VIRTIO_BLK_T_DISCARD) ? 0ULL : sector;
    *completion = 0xFF;
    descriptors[0] = (VringDescriptor){
        .address = dev->dma_address + VBLK_REQUEST_OFFSET,
        .length = sizeof(*request),
        .flags = VRING_DESC_F_NEXT,
        .next = type == VIRTIO_BLK_T_FLUSH ? 2 : 1,
    };
    descriptors[1] = (VringDescriptor){
        .address = dev->dma_address + VBLK_DATA_OFFSET,
        .length = byte_len,
        .flags = (uint16_t)(VRING_DESC_F_NEXT
            | (type == VIRTIO_BLK_T_IN ? VRING_DESC_F_WRITE : 0)),
        .next = 2,
    };
    descriptors[2] = (VringDescriptor){
        .address = dev->dma_address + VBLK_STATUS_OFFSET,
        .length = 1,
        .flags = VRING_DESC_F_WRITE,
    };
    available->ring[dev->available_index % VBLK_QUEUE_SIZE] = 0;
    neva_memory_barrier();
    dev->available_index++;
    available->index = dev->available_index;
    neva_memory_barrier();
    // Flush descriptors + avail ring and request/write payload for non-coherent
    // ARM64 DMA engines before kicking hardware.
    blk_dma_sync(dev, DMA_BUFFER_RPC_SYNC_FOR_DEVICE, 0U,
                 VBLK_QUEUE_SIZE * sizeof(VringDescriptor) + sizeof(VringAvailable));
    blk_dma_sync(dev, DMA_BUFFER_RPC_SYNC_FOR_DEVICE, VBLK_REQUEST_OFFSET,
                 sizeof(*request)
                     + ((type == VIRTIO_BLK_T_OUT || type == VIRTIO_BLK_T_DISCARD)
                            ? byte_len : 0U));
    blk_dma_sync(dev, DMA_BUFFER_RPC_SYNC_FOR_DEVICE, VBLK_STATUS_OFFSET, 64U);
    reg_write(dev, VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    int irq_consumed = 0;
    uint32_t wait_rounds = 0;
    for (;;) {
        for (uint32_t spin = 0; spin < 256U; spin++) {
            neva_memory_barrier();
            if (used->index != dev->used_index) {
                goto completed;
            }
        }
        blk_dma_sync(dev, DMA_BUFFER_RPC_SYNC_FOR_CPU, VBLK_USED_OFFSET,
                     sizeof(VringUsed));
        if (used->index != dev->used_index) {
            goto completed;
        }
        if (dev->irq_handle) {
            if (wait_rounds >= 64U) break;
            wait_rounds++;
            uint64_t now_ns = virtio_blk_now_ns(dev);
            NevaStatus wait = sys_event_wait(
                dev->irq_event, now_ns + 5000000000ULL, 0);
            if (wait != NEVA_STATUS_OK) {
                log_blk_err_sector("DRV_VIRTIO_BLK: wait fail=",
                                   (int64_t)wait, NULL, 0, sector);
                return -1;
            }
            blk_dma_sync(dev, DMA_BUFFER_RPC_SYNC_FOR_CPU, VBLK_USED_OFFSET,
                         sizeof(VringUsed));
            neva_memory_barrier();
            if (used->index != dev->used_index) {
                irq_consumed = 1;
                goto completed;
            }
            // Acknowledge any stale interrupt before waiting again.
            if (complete_blk_irq(dev, sector) < 0) return -1;
        } else {
            if (wait_rounds >= 40000U) break;
            wait_rounds++;
            sys_yield();
        }
    }
    neva_log_u64(NEVA_LOG_ERR, "DRV_VIRTIO_BLK: timeout sector=", sector);
    return -1;

completed:
    dev->used_index = used->index;
    if (dev->irq_handle) {
        if (irq_consumed
            || sys_event_wait(dev->irq_event, 0, EVENT_WAIT_NONBLOCK)
                   == NEVA_STATUS_OK) {
            if (complete_blk_irq(dev, sector) < 0) return -1;
        } else {
            uint32_t interrupt = reg_read(
                dev, VIRTIO_MMIO_INTERRUPT_STATUS);
            if (interrupt) {
                reg_write(dev, VIRTIO_MMIO_INTERRUPT_ACK, interrupt);
            }
        }
    } else {
        uint32_t interrupt = reg_read(
            dev, VIRTIO_MMIO_INTERRUPT_STATUS);
        if (interrupt) {
            reg_write(dev, VIRTIO_MMIO_INTERRUPT_ACK, interrupt);
        }
    }
    blk_dma_sync(dev, DMA_BUFFER_RPC_SYNC_FOR_CPU, VBLK_STATUS_OFFSET, 64U);
    if (*completion != VIRTIO_BLK_S_OK) {
        log_blk_err_sector("DRV_VIRTIO_BLK: status fail=",
                           (int64_t)*completion, NULL, 0, sector);
        return -1;
    }
    if (type == VIRTIO_BLK_T_IN) {
        blk_dma_sync(dev, DMA_BUFFER_RPC_SYNC_FOR_CPU, VBLK_DATA_OFFSET,
                     byte_len);
        memcpy(bytes, data, byte_len);
    }
    return 0;
}

static int virtio_blk_query_info(void* ctx, NevaBlockHwInfo* out) {
    const VirtioBlkDevice* dev = (const VirtioBlkDevice*)ctx;
    if (!dev || !out) return -1;
    uint32_t vol_flags = NEVA_BLOCK_VOLUME_FLAG_READ
        | NEVA_BLOCK_VOLUME_FLAG_WRITE;
    uint64_t caps = NEVA_BLOCK_CAP_READ | NEVA_BLOCK_CAP_WRITE
        | NEVA_BLOCK_CAP_QUEUE_RING;
    if (dev->flush_supported) {
        vol_flags |= NEVA_BLOCK_VOLUME_FLAG_FLUSH;
        caps |= NEVA_BLOCK_CAP_FLUSH;
    }
    if (dev->discard_supported) {
        vol_flags |= NEVA_BLOCK_VOLUME_FLAG_DISCARD;
        caps |= NEVA_BLOCK_CAP_DISCARD;
    }
    *out = (NevaBlockHwInfo){
        .volume_id = 1ULL,
        .sector_count = dev->sector_count,
        .logical_block_size = 512U,
        .physical_block_size = 512U,
        .reset_generation = dev->reset_generation,
        .volume_flags = vol_flags,
        .capabilities = caps,
    };
    return 0;
}

static int virtio_blk_read_sectors(void* ctx, uint64_t start_sector,
                                 uint32_t sector_count, uint8_t* out) {
    VirtioBlkDevice* dev = (VirtioBlkDevice*)ctx;
    if (!dev || !out || sector_count == 0 || sector_count > VBLK_MAX_SECTORS
        || start_sector >= dev->sector_count
        || sector_count > dev->sector_count - start_sector) {
        return -1;
    }
    return submit_io(dev, VIRTIO_BLK_T_IN, start_sector, sector_count, out);
}

static int virtio_blk_write_sectors(void* ctx, uint64_t start_sector,
                                  uint32_t sector_count, const uint8_t* in) {
    VirtioBlkDevice* dev = (VirtioBlkDevice*)ctx;
    if (!dev || !in || sector_count == 0 || sector_count > VBLK_MAX_SECTORS
        || start_sector >= dev->sector_count
        || sector_count > dev->sector_count - start_sector) {
        return -1;
    }
    return submit_io(dev, VIRTIO_BLK_T_OUT, start_sector, sector_count,
                     (void*)(uintptr_t)in);
}

static int virtio_blk_read_sector(void* ctx, uint64_t sector, uint8_t* out_512) {
    return virtio_blk_read_sectors(ctx, sector, 1U, out_512);
}

static int virtio_blk_write_sector(void* ctx, uint64_t sector,
                                   const uint8_t* in_512) {
    return virtio_blk_write_sectors(ctx, sector, 1U, in_512);
}

static int virtio_blk_flush(void* ctx) {
    VirtioBlkDevice* dev = (VirtioBlkDevice*)ctx;
    if (!dev || !dev->flush_supported) return -1;
    return submit_io(dev, VIRTIO_BLK_T_FLUSH, 0, 0, NULL);
}

static int virtio_blk_discard(void* ctx, uint64_t start_sector,
                              uint64_t sector_count) {
    VirtioBlkDevice* dev = (VirtioBlkDevice*)ctx;
    if (!dev || !dev->discard_supported || sector_count == 0
        || sector_count > UINT32_MAX
        || start_sector >= dev->sector_count
        || sector_count > dev->sector_count - start_sector) {
        return -1;
    }
    return submit_io(dev, VIRTIO_BLK_T_DISCARD, start_sector,
                     (uint32_t)sector_count, NULL);
}

static const NevaBlockHwOps g_virtio_blk_ops = {
    .query_info = virtio_blk_query_info,
    .read_sector = virtio_blk_read_sector,
    .write_sector = virtio_blk_write_sector,
    .flush = virtio_blk_flush,
    .read_sectors = virtio_blk_read_sectors,
    .write_sectors = virtio_blk_write_sectors,
    .discard = virtio_blk_discard,
};

void main(void) {
    if (open_device_resources(&g_dev) < 0) {
        sys_exit(1);
    }
    neva_log_ok("DRV_VIRTIO_BLK: ready");
    if (neva_block_port_run_service(&g_virtio_blk_ops, &g_dev, "blk0") < 0) {
        sys_exit(1);
    }
}
