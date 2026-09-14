#include "libneva.h"

#include "device_abi.h"
#include "block_service.h"
#if NEVA_SILT_SD
#include "dw_sd.h"
#endif

#define INITD_CONTROL_READY 1U
#define BLOCKD_DEVICE_COUNT 4U
#define BLOCKD_SCRATCH_DEVICE_INDEX 3U
#define BLOCKD_FAT_DEVICE_INDEX 2U
#define BLOCKD_EXT4_DEVICE_INDEX 1U
#define BLOCKD_NEVFS_DEVICE_INDEX 0U

#define VIRTIO_MAGIC 0x74726976U
#define VIRTIO_DEVICE_BLOCK 2U
#define VIRTIO_STATUS_ACKNOWLEDGE 1U
#define VIRTIO_STATUS_DRIVER 2U
#define VIRTIO_STATUS_DRIVER_OK 4U
#define VIRTIO_STATUS_FEATURES_OK 8U
#define VIRTIO_STATUS_FAILED 128U
#define VIRTIO_F_VERSION_1 (1ULL << 32)
#define VIRTIO_BLK_F_FLUSH (1ULL << 9)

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
#define BLOCKD_QUEUE_SIZE 8U
#define BLOCKD_DMA_BYTES 16384U
#define BLOCKD_USED_OFFSET 4096U
#define BLOCKD_REQUEST_OFFSET 8192U
#define BLOCKD_DATA_OFFSET (BLOCKD_REQUEST_OFFSET + 16U)
#define BLOCKD_STATUS_OFFSET (BLOCKD_DATA_OFFSET + 512U)
#define VIRTIO_BLK_T_IN 0U
#define VIRTIO_BLK_T_OUT 1U
#define VIRTIO_BLK_T_FLUSH 4U
#define VIRTIO_BLK_S_OK 0U
#define BLOCKD_VOLUME_ID 1ULL
#define BLOCKD_FAT_VOLUME_ID 2ULL
#define BLOCKD_EXT4_VOLUME_ID 3ULL
#define BLOCKD_NEVFS_VOLUME_ID 4ULL
#define BLOCKD_CLIENT_QUEUE_MAX 4U
#define BLOCKD_CLIENT_DATA_BYTES 4096U
#define BLOCKD_CLIENT_SECTORS_MAX 8U

typedef struct {
    uint64_t address;
    uint32_t length;
    uint16_t flags;
    uint16_t next;
} VringDescriptor;

typedef struct {
    uint16_t flags;
    uint16_t index;
    uint16_t ring[BLOCKD_QUEUE_SIZE];
    uint16_t used_event;
} VringAvailable;

typedef struct {
    uint32_t id;
    uint32_t length;
} VringUsedElement;

typedef struct {
    uint16_t flags;
    uint16_t index;
    VringUsedElement ring[BLOCKD_QUEUE_SIZE];
    uint16_t available_event;
} VringUsed;

typedef struct {
    uint32_t type;
    uint32_t reserved;
    uint64_t sector;
} VirtioBlockRequest;

_Static_assert(sizeof(VringDescriptor) == 16, "virtio descriptor layout");
_Static_assert(sizeof(VirtioBlockRequest) == 16, "virtio request layout");

typedef struct {
#if NEVA_SILT_SD
    DwSd sd;
    uint64_t partition_start;
#endif
    uint8_t* ram; // Private EL0 seed; writes disappear when this service exits.
    volatile uint32_t* registers;
    uint8_t* dma;
    uint64_t dma_address;
    uint64_t sector_count;
    uint16_t available_index;
    uint16_t used_index;
    uint32_t version;
    uint32_t irq_handle;
    uint32_t irq_event;
    uint32_t irq_generation;
    uint32_t reset_generation;
    uint32_t system_handle;
    uint64_t irq_observed_count;
    uint8_t flush_supported;
    uint8_t irq_delivery_reported;
} BlockDevice;

typedef struct {
    uint8_t active;
    uint32_t ring_handle;
    uint32_t data_handle;
    uint32_t generation;
    uint32_t volume_generation;
    uint32_t flags;
    uint32_t queue_depth;
    uint32_t maximum_request_sectors;
    uint64_t object_id;
    uint64_t volume_id;
    uint32_t device_index;
    uint32_t owner_pid;
    uint64_t start_sector;
    uint64_t sector_count;
    NevaBlockRingHeaderV1* ring;
    uint8_t* data;
} BlockClientQueue;

static BlockClientQueue g_client_queues[BLOCKD_CLIENT_QUEUE_MAX];
static uint64_t g_next_queue_id = 16;
static uint64_t g_reclaimed_queues;
static uint32_t g_scratch_flush_calls;

typedef struct {
    uint32_t pid;
    uint32_t state;
    uint32_t parent_pid;
    uint32_t uid;
    uint32_t gid;
    uint32_t reserved;
} BlockdProcessInfo;

typedef struct {
    uint64_t id;
    BlockDevice* device;
    uint32_t device_index;
    uint64_t start_sector;
    uint64_t sector_count;
} BlockVolumeSpec;

static int volume_spec(BlockDevice devices[BLOCKD_DEVICE_COUNT],
                       uint64_t volume_id,
                       BlockVolumeSpec* output) {
    if (!devices || !output) return 0;
    BlockVolumeSpec spec = { .id = volume_id };
    if (volume_id == BLOCKD_VOLUME_ID) {
        spec.device_index = BLOCKD_SCRATCH_DEVICE_INDEX;
    } else if (volume_id == BLOCKD_FAT_VOLUME_ID) {
        spec.device_index = BLOCKD_FAT_DEVICE_INDEX;
    } else if (volume_id == BLOCKD_EXT4_VOLUME_ID) {
        spec.device_index = BLOCKD_EXT4_DEVICE_INDEX;
    } else if (volume_id == BLOCKD_NEVFS_VOLUME_ID) {
        spec.device_index = BLOCKD_NEVFS_DEVICE_INDEX;
    } else {
        return 0;
    }
    spec.device = &devices[spec.device_index];
    spec.sector_count = spec.device->sector_count;
    if (spec.sector_count == 0) return 0;
    *output = spec;
    return 1;
}

static int fail_stage(const char* stage) {
    neva_print("B4_BLOCKD: stage=");
    neva_println(stage);
    return -1;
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

static inline uint32_t reg_read(BlockDevice* device, uint32_t offset) {
    return device->registers[offset / sizeof(uint32_t)];
}

static inline void reg_write(BlockDevice* device, uint32_t offset,
                             uint32_t value) {
    device->registers[offset / sizeof(uint32_t)] = value;
}

static inline void memory_barrier(void) {
    __asm__ volatile("dmb ish" ::: "memory");
}

static uint64_t read_features(BlockDevice* device) {
    reg_write(device, VIRTIO_MMIO_DEVICE_FEATURES_SEL, 0);
    uint64_t features = reg_read(device, VIRTIO_MMIO_DEVICE_FEATURES);
    if (device->version == 2) {
        reg_write(device, VIRTIO_MMIO_DEVICE_FEATURES_SEL, 1);
        features |= (uint64_t)reg_read(device, VIRTIO_MMIO_DEVICE_FEATURES) << 32;
    }
    return features;
}

static int setup_transport(BlockDevice* device) {
    if (reg_read(device, VIRTIO_MMIO_MAGIC_VALUE) != VIRTIO_MAGIC
        || reg_read(device, VIRTIO_MMIO_DEVICE_ID) != VIRTIO_DEVICE_BLOCK) {
        return fail_stage("virtio-identity");
    }
    device->version = reg_read(device, VIRTIO_MMIO_VERSION);
    if (device->version != 1 && device->version != 2) {
        return fail_stage("virtio-version");
    }
    reg_write(device, VIRTIO_MMIO_STATUS, 0);
    memory_barrier();
    uint32_t reset_wait = 0;
    while (reset_wait < 1000000U
           && reg_read(device, VIRTIO_MMIO_STATUS) != 0) {
        if ((reset_wait & 0xFFFFU) == 0) sys_yield();
        reset_wait++;
    }
    if (reg_read(device, VIRTIO_MMIO_STATUS) != 0) {
        return fail_stage("virtio-reset");
    }
    uint32_t status = VIRTIO_STATUS_ACKNOWLEDGE;
    reg_write(device, VIRTIO_MMIO_STATUS, status);
    status |= VIRTIO_STATUS_DRIVER;
    reg_write(device, VIRTIO_MMIO_STATUS, status);
    uint64_t offered = read_features(device);
    if (device->version == 2 && (offered & VIRTIO_F_VERSION_1) == 0) {
        reg_write(device, VIRTIO_MMIO_STATUS, status | VIRTIO_STATUS_FAILED);
        return fail_stage("virtio-version1-feature");
    }
    uint64_t accepted = offered & VIRTIO_BLK_F_FLUSH;
    if (device->version == 2) accepted |= VIRTIO_F_VERSION_1;
    device->flush_supported = (accepted & VIRTIO_BLK_F_FLUSH) != 0;
    reg_write(device, VIRTIO_MMIO_DRIVER_FEATURES_SEL, 0);
    reg_write(device, VIRTIO_MMIO_DRIVER_FEATURES, (uint32_t)accepted);
    if (device->version == 2) {
        reg_write(device, VIRTIO_MMIO_DRIVER_FEATURES_SEL, 1);
        reg_write(device, VIRTIO_MMIO_DRIVER_FEATURES,
                  (uint32_t)(accepted >> 32));
        status |= VIRTIO_STATUS_FEATURES_OK;
        reg_write(device, VIRTIO_MMIO_STATUS, status);
        if ((reg_read(device, VIRTIO_MMIO_STATUS)
             & VIRTIO_STATUS_FEATURES_OK) == 0) {
            return fail_stage("virtio-features-ok");
        }
    }
    reg_write(device, VIRTIO_MMIO_QUEUE_SEL, 0);
    uint32_t maximum = reg_read(device, VIRTIO_MMIO_QUEUE_NUM_MAX);
    if (maximum < BLOCKD_QUEUE_SIZE) return fail_stage("virtio-queue-max");
    reg_write(device, VIRTIO_MMIO_QUEUE_NUM, BLOCKD_QUEUE_SIZE);
    if (device->version == 1) {
        if ((device->dma_address >> 12) > UINT32_MAX) {
            return fail_stage("virtio-legacy-address");
        }
        reg_write(device, VIRTIO_MMIO_GUEST_PAGE_SIZE, 4096);
        reg_write(device, VIRTIO_MMIO_QUEUE_ALIGN, 4096);
        reg_write(device, VIRTIO_MMIO_QUEUE_PFN,
                  (uint32_t)(device->dma_address >> 12));
    } else {
        uint64_t descriptor = device->dma_address;
        uint64_t available = device->dma_address
            + BLOCKD_QUEUE_SIZE * sizeof(VringDescriptor);
        uint64_t used = device->dma_address + BLOCKD_USED_OFFSET;
        reg_write(device, VIRTIO_MMIO_QUEUE_DESC_LOW, (uint32_t)descriptor);
        reg_write(device, VIRTIO_MMIO_QUEUE_DESC_HIGH,
                  (uint32_t)(descriptor >> 32));
        reg_write(device, VIRTIO_MMIO_QUEUE_AVAIL_LOW, (uint32_t)available);
        reg_write(device, VIRTIO_MMIO_QUEUE_AVAIL_HIGH,
                  (uint32_t)(available >> 32));
        reg_write(device, VIRTIO_MMIO_QUEUE_USED_LOW, (uint32_t)used);
        reg_write(device, VIRTIO_MMIO_QUEUE_USED_HIGH,
                  (uint32_t)(used >> 32));
        reg_write(device, VIRTIO_MMIO_QUEUE_READY, 1);
    }
    status |= VIRTIO_STATUS_DRIVER_OK;
    reg_write(device, VIRTIO_MMIO_STATUS, status);
    memory_barrier();
    uint32_t capacity_low = reg_read(device, VIRTIO_MMIO_CONFIG);
    uint32_t capacity_high = reg_read(device, VIRTIO_MMIO_CONFIG + 4);
    device->sector_count = ((uint64_t)capacity_high << 32) | capacity_low;
    return device->sector_count ? 0 : fail_stage("virtio-capacity");
}

#if NEVA_SILT_SD
static uint32_t sd_read(void* context, uint32_t offset) {
    BlockDevice* block = context;
    uintptr_t address = (uintptr_t)block->registers + offset;
    uint32_t value;
    // The confined MMIO fault ABI accepts this exact 32-bit instruction form.
    __asm__ volatile("ldr %w0, [%1]" : "=r"(value) : "r"(address) : "memory");
    return value;
}
static void sd_write(void* context, uint32_t offset, uint32_t value) {
    BlockDevice* block = context;
    uintptr_t address = (uintptr_t)block->registers + offset;
    __asm__ volatile("str %w0, [%1]" : : "r"(value), "r"(address) : "memory");
}
static uint64_t sd_milliseconds(void* context) {
    BlockDevice* block = context;
    return sys_rpc(block->system_handle, SYSTEM_RPC_UPTIME, 0, 0);
}
static void sd_relax(void* context) {
    (void)context;
    // A command completes in microseconds. Timer IRQs still preempt this poll;
    // a scheduler round trip for each status check needlessly delays the FIFO.
    __asm__ volatile("yield" ::: "memory");
}
static int sd_failure(BlockDevice* block, const char* stage) {
    neva_print("SILT_SD: command="); neva_print_int(block->sd.command);
    neva_print(" status="); neva_print_int(block->sd.status); neva_putc('\n');
    return fail_stage(stage);
}
static int setup_sd(BlockDevice* block) {
    block->sd = (DwSd){.context = block, .read = sd_read, .write = sd_write,
        .milliseconds = sd_milliseconds, .relax = sd_relax};
    if (dw_sd_init(&block->sd) < 0) return sd_failure(block, "sd-init");
    neva_print("SILT_SD: card sectors="); neva_print_int(block->sd.sectors); neva_putc('\n');
    uint8_t mbr[512], check[512];
    uint64_t started = sd_milliseconds(block);
    if (dw_sd_sector(&block->sd, 0, mbr, 0) < 0) return sd_failure(block, "sd-read-mbr");
    neva_print("SILT_SD: PIO sector read ms=");
    neva_print_int(sd_milliseconds(block) - started); neva_putc('\n');
    if (dw_sd_sector(&block->sd, 0, check, 0) < 0) return sd_failure(block, "sd-read-check");
    if (memcmp(mbr, check, sizeof(mbr))) return fail_stage("sd-read-unstable");
    uint32_t crc = 0xffffffffU;
    for (unsigned i = 0; i < sizeof(mbr); i++) {
        crc ^= mbr[i];
        for (unsigned bit = 0; bit < 8; bit++)
            crc = (crc >> 1) ^ ((crc & 1U) ? 0xedb88320U : 0U);
    }
    neva_print("SILT_SD: sector zero CRC32(decimal)=");
    neva_print_int(~crc); neva_putc('\n');
    neva_println("SILT_SD: sector zero read; validating Silt partition map");
    if (silt_sd_partition(mbr, block->sd.sectors, &block->partition_start,
                          &block->sector_count) < 0) return fail_stage("sd-partition-map");
    block->flush_supported = 1;
    neva_print("SILT_SD: root start="); neva_print_int(block->partition_start);
    neva_print(" sectors="); neva_print_int(block->sector_count); neva_putc('\n');
    return 0;
}
#endif

static int submit(BlockDevice* device, uint32_t type, uint64_t sector,
                  void* bytes) {
#if NEVA_SILT_SD
    if (device->sd.sectors) {
        if (type == VIRTIO_BLK_T_FLUSH) return dw_sd_flush(&device->sd);
        if (sector >= device->sector_count
            || (type != VIRTIO_BLK_T_IN && type != VIRTIO_BLK_T_OUT)) return -1;
        int status = dw_sd_sector(&device->sd, device->partition_start + sector,
                                  bytes, type == VIRTIO_BLK_T_OUT);
        if (status < 0) return sd_failure(device, "sd-transfer");
        return status;
    }
#endif
    if (device->ram) {
        if (type == VIRTIO_BLK_T_FLUSH) return 0;
        if (!bytes || sector >= device->sector_count) return -1;
        uint8_t* address = device->ram + sector * 512U;
        if (type == VIRTIO_BLK_T_IN) memcpy(bytes, address, 512U);
        else if (type == VIRTIO_BLK_T_OUT) memcpy(address, bytes, 512U);
        else return -1;
        return 0;
    }
    VringDescriptor* descriptors = (VringDescriptor*)device->dma;
    VringAvailable* available = (VringAvailable*)(device->dma
        + BLOCKD_QUEUE_SIZE * sizeof(VringDescriptor));
    VringUsed* used = (VringUsed*)(device->dma + BLOCKD_USED_OFFSET);
    VirtioBlockRequest* request = (VirtioBlockRequest*)(device->dma
        + BLOCKD_REQUEST_OFFSET);
    uint8_t* data = device->dma + BLOCKD_DATA_OFFSET;
    uint8_t* completion = device->dma + BLOCKD_STATUS_OFFSET;
    if (type == VIRTIO_BLK_T_OUT) {
        for (uint32_t i = 0; i < 512; i++) data[i] = ((uint8_t*)bytes)[i];
    }
    request->type = type;
    request->reserved = 0;
    request->sector = sector;
    *completion = 0xFF;
    descriptors[0] = (VringDescriptor){
        .address = device->dma_address + BLOCKD_REQUEST_OFFSET,
        .length = sizeof(*request),
        .flags = VRING_DESC_F_NEXT,
        .next = type == VIRTIO_BLK_T_FLUSH ? 2 : 1,
    };
    descriptors[1] = (VringDescriptor){
        .address = device->dma_address + BLOCKD_DATA_OFFSET,
        .length = type == VIRTIO_BLK_T_FLUSH ? 0 : 512,
        .flags = (uint16_t)(VRING_DESC_F_NEXT
            | (type == VIRTIO_BLK_T_IN ? VRING_DESC_F_WRITE : 0)),
        .next = 2,
    };
    descriptors[2] = (VringDescriptor){
        .address = device->dma_address + BLOCKD_STATUS_OFFSET,
        .length = 1,
        .flags = VRING_DESC_F_WRITE,
    };
    available->ring[device->available_index % BLOCKD_QUEUE_SIZE] = 0;
    memory_barrier();
    device->available_index++;
    available->index = device->available_index;
    memory_barrier();
    reg_write(device, VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    for (uint32_t spin = 0; spin < 10000000U; spin++) {
        memory_barrier();
        if (used->index != device->used_index) {
            device->used_index = used->index;
            if (device->irq_handle) {
                // The used-ring store precedes the interrupt assertion. Do not
                // clear the device interrupt before the kernel has observed it;
                // that can collapse the level before GIC delivery.
                uint64_t uptime_ms = sys_rpc(
                    device->system_handle, SYSTEM_RPC_UPTIME, 0, 0);
                NevaStatus wait = sys_event_wait(
                    device->irq_event, (uptime_ms + 100U) * 1000000ULL, 0);
                if (wait == NEVA_STATUS_OK) {
                    device->irq_observed_count++;
                    if (!device->irq_delivery_reported) {
                        neva_println("B4_EL0_IRQ: delivered PASS");
                        device->irq_delivery_reported = 1;
                    }
                    uint32_t interrupt = reg_read(
                        device, VIRTIO_MMIO_INTERRUPT_STATUS);
                    if (interrupt) {
                        reg_write(device, VIRTIO_MMIO_INTERRUPT_ACK, interrupt);
                    }
                    NevaIrqCompleteV1 complete = {
                        .magic = NEVA_IRQ_COMPLETE_MAGIC,
                        .version = NEVA_DEVICE_ABI_VERSION,
                        .size = sizeof(complete),
                        .expected_generation = device->irq_generation,
                        .observed_count = device->irq_observed_count,
                    };
                    if ((NevaStatus)(int64_t)sys_rpc(
                            device->irq_handle, IRQ_RPC_COMPLETE,
                            (uint64_t)(uintptr_t)&complete, sizeof(complete))
                        != NEVA_STATUS_OK) {
                        return -1;
                    }
                } else {
                    neva_print("D4_BLOCK_IRQ: wait="); neva_print_int(wait);
                    neva_print(" sector="); neva_print_int(sector);
                    neva_print(" observed="); neva_print_int(device->irq_observed_count);
                    neva_print(" status="); neva_print_int(reg_read(device, VIRTIO_MMIO_INTERRUPT_STATUS));
                    neva_putc('\n');
                    return -1;
                }
            } else {
                uint32_t interrupt = reg_read(
                    device, VIRTIO_MMIO_INTERRUPT_STATUS);
                if (interrupt) {
                    reg_write(device, VIRTIO_MMIO_INTERRUPT_ACK, interrupt);
                }
            }
            if (*completion != VIRTIO_BLK_S_OK) return -1;
            if (type == VIRTIO_BLK_T_IN) {
                for (uint32_t i = 0; i < 512; i++) ((uint8_t*)bytes)[i] = data[i];
            }
            return 0;
        }
        if ((spin & 0xFFFFU) == 0) sys_yield();
    }
    return -1;
}

static int open_typed_device(BlockDevice* block, uint32_t block_index) {
    uint32_t catalog = startup_handle(
        "devices", NEVA_OBJECT_TYPE_DEVICE_CATALOG);
    if (!catalog) return fail_stage("catalog-handle");
    NevaDeviceCatalogInfoV1 catalog_info;
    if ((NevaStatus)(int64_t)sys_rpc(
            catalog, DEVICE_CATALOG_RPC_QUERY,
            (uint64_t)(uintptr_t)&catalog_info, sizeof(catalog_info))
            != NEVA_STATUS_OK) {
        return fail_stage("catalog-query");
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
        return fail_stage("catalog-list");
    }
    int selected = -1;
    uint32_t blocks_seen = 0;
    for (uint16_t index = 0; index < listing.header.entry_count; index++) {
        if (listing.entries[index].device_class != NEVA_DEVICE_BLOCK) continue;
        if (blocks_seen++ == block_index) {
            selected = index;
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
        .expected_generation = catalog_info.generation,
        .entry_index = (uint16_t)selected,
        .requested_rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
            | HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_ADMIN
            | HANDLE_RIGHT_TRANSFER,
    };
    int64_t device_result = (int64_t)sys_rpc(
        catalog, DEVICE_CATALOG_RPC_OPEN, (uint64_t)(uintptr_t)&open,
        sizeof(open));
    if (device_result <= 0 || device_result > UINT32_MAX) {
        return fail_stage("device-open");
    }
    uint32_t device = (uint32_t)device_result;
    NevaDeviceInfoV1 device_info;
    if ((NevaStatus)(int64_t)sys_rpc(
            device, DEVICE_RPC_QUERY, (uint64_t)(uintptr_t)&device_info,
            sizeof(device_info)) != NEVA_STATUS_OK) {
        return fail_stage("device-query");
    }
    if (device_info.device_class != NEVA_DEVICE_BLOCK) {
        return fail_stage("device-class");
    }
    if (device_info.irq_count != 1) return fail_stage("irq-count");
    if (device_info.mmio_count != 1) return fail_stage("mmio-count");
    block->reset_generation = device_info.reset_generation;
    NevaDeviceResourceOpenV1 open_irq = {
        .magic = NEVA_DEVICE_RESOURCE_OPEN_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(open_irq),
        .expected_reset_generation = device_info.reset_generation,
        .requested_rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
            | HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_ADMIN,
    };
    int64_t irq_result = (int64_t)sys_rpc(
        device, DEVICE_RPC_OPEN_IRQ, (uint64_t)(uintptr_t)&open_irq,
        sizeof(open_irq));
    if (irq_result <= 0 || irq_result > UINT32_MAX) {
        return fail_stage("irq-open");
    }
    block->irq_handle = (uint32_t)irq_result;
    block->system_handle = startup_handle("system", 0);
    NevaIrqInfoV1 irq_info;
    if ((NevaStatus)(int64_t)sys_rpc(
            block->irq_handle, IRQ_RPC_QUERY,
            (uint64_t)(uintptr_t)&irq_info, sizeof(irq_info))
        != NEVA_STATUS_OK) {
        return fail_stage("irq-query");
    }
    int64_t event = sys_event_create(0, 1);
    if (event <= 0 || event > UINT32_MAX) return fail_stage("irq-event");
    block->irq_event = (uint32_t)event;
    NevaIrqBindV1 bind_irq = {
        .magic = NEVA_IRQ_BIND_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(bind_irq),
        .event_handle = block->irq_event,
        .expected_generation = irq_info.generation,
        .flags = NEVA_IRQ_FLAG_MASK_ON_DELIVERY,
    };
    int64_t irq_generation = (int64_t)sys_rpc(
        block->irq_handle, IRQ_RPC_BIND_EVENT,
        (uint64_t)(uintptr_t)&bind_irq, sizeof(bind_irq));
    if (irq_generation <= 0 || irq_generation > UINT32_MAX) {
        neva_print("B4_BLOCKD: irq-bind status=");
        neva_print_int((uint64_t)irq_generation);
        neva_putc('\n');
        return fail_stage("irq-bind");
    }
    block->irq_generation = (uint32_t)irq_generation;
    NevaDeviceResourceOpenV1 open_mmio = {
        .magic = NEVA_DEVICE_RESOURCE_OPEN_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(open_mmio),
        .expected_reset_generation = device_info.reset_generation,
        .requested_rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
            | HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT,
    };
    int64_t mmio_result = (int64_t)sys_rpc(
        device, DEVICE_RPC_OPEN_MMIO, (uint64_t)(uintptr_t)&open_mmio,
        sizeof(open_mmio));
    if (mmio_result <= 0 || mmio_result > UINT32_MAX) {
        return fail_stage("mmio-open");
    }
    uint32_t mmio = (uint32_t)mmio_result;
    NevaMmioMapV1 map = {
        .magic = NEVA_MMIO_MAP_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(map),
        .length = NEVA_SILT_SD ? 0x204 : 0x200,
        .flags = NEVA_MMIO_FLAGS_MASK,
    };
    int64_t mapped = (int64_t)sys_rpc(
        mmio, MMIO_RPC_MAP, (uint64_t)(uintptr_t)&map, sizeof(map));
    if (mapped <= 0) return fail_stage("mmio-map");
    block->registers = (volatile uint32_t*)(uintptr_t)mapped;
#if NEVA_SILT_SD
    if (device_info.device_id != 0x524b534400000001ULL
        || device_info.dma_mode != NEVA_DMA_NONE) return fail_stage("sd-identity");
    return setup_sd(block);
#endif
    NevaDmaDomainCreateV1 create_domain = {
        .magic = NEVA_DMA_DOMAIN_CREATE_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(create_domain),
        .mode_ceiling = NEVA_DMA_BOUNCE,
        .maximum_buffers = 4,
        .maximum_bytes = 64U * 1024U,
    };
    int64_t domain_result = (int64_t)sys_rpc(
        device, DEVICE_RPC_OPEN_DMA_DOMAIN,
        (uint64_t)(uintptr_t)&create_domain, sizeof(create_domain));
    if (domain_result <= 0 || domain_result > UINT32_MAX) {
        return fail_stage("dma-domain");
    }
    uint32_t domain = (uint32_t)domain_result;
    NevaDmaAllocateV1 allocate = {
        .magic = NEVA_DMA_ALLOC_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(allocate),
        .byte_length = BLOCKD_DMA_BYTES,
        .alignment = 4096,
        .flags = NEVA_DMA_FLAGS_MASK,
    };
    int64_t buffer_result = (int64_t)sys_rpc(
        domain, DMA_DOMAIN_RPC_ALLOCATE,
        (uint64_t)(uintptr_t)&allocate, sizeof(allocate));
    if (buffer_result <= 0 || buffer_result > UINT32_MAX) {
        return fail_stage("dma-allocate");
    }
    uint32_t buffer = (uint32_t)buffer_result;
    NevaDmaBufferInfoV1 buffer_info;
    if ((NevaStatus)(int64_t)sys_rpc(
            buffer, DMA_BUFFER_RPC_QUERY,
            (uint64_t)(uintptr_t)&buffer_info, sizeof(buffer_info))
            != NEVA_STATUS_OK) {
        return fail_stage("dma-query");
    }
    int64_t dma_mapping = (int64_t)sys_rpc(
        buffer, DMA_BUFFER_RPC_MAP_CPU, 0, 0);
    if (dma_mapping <= 0) return fail_stage("dma-map");
    block->dma = (uint8_t*)(uintptr_t)dma_mapping;
    block->dma_address = buffer_info.device_address;
    return setup_transport(block);
}

static int self_test(BlockDevice* device) {
    uint8_t original[512];
    uint8_t pattern[512];
    uint8_t observed[512];
    uint64_t sector = device->sector_count - 1U;
    for (uint32_t i = 0; i < sizeof(pattern); i++) {
        pattern[i] = (uint8_t)(i ^ 0xB4U);
        observed[i] = 0;
    }
    if (submit(device, VIRTIO_BLK_T_IN, sector, original) < 0
        || submit(device, VIRTIO_BLK_T_OUT, sector, pattern) < 0
        || (device->flush_supported
            && submit(device, VIRTIO_BLK_T_FLUSH, 0, NULL) < 0)
        || submit(device, VIRTIO_BLK_T_IN, sector, observed) < 0) {
        return fail_stage("io-submit");
    }
    int equal = 1;
    for (uint32_t i = 0; i < sizeof(pattern); i++) {
        if (pattern[i] != observed[i]) equal = 0;
    }
    int restore = submit(device, VIRTIO_BLK_T_OUT, sector, original);
    if (device->flush_supported
        && submit(device, VIRTIO_BLK_T_FLUSH, 0, NULL) < 0) {
        restore = -1;
    }
    return equal && restore == 0 && device->flush_supported
        ? 0 : fail_stage("io-verify-restore");
}

static void close_client_queue(BlockClientQueue* queue) {
    if (!queue || !queue->active) return;
    if (queue->ring) (void)sys_shm_unmap(queue->ring_handle);
    if (queue->ring_handle) (void)sys_handle_close(queue->ring_handle);
    if (queue->data) (void)sys_shm_unmap(queue->data_handle);
    if (queue->data_handle) (void)sys_handle_close(queue->data_handle);
    *queue = (BlockClientQueue){ 0 };
}

static int process_alive(uint32_t system, uint32_t pid) {
    BlockdProcessInfo processes[64];
    int64_t count = (int64_t)sys_rpc(
        system, SYSTEM_RPC_PROC_LIST,
        (uint64_t)(uintptr_t)processes, sizeof(processes));
    if (count < 0 || count > 64) return 1;
    for (int64_t i = 0; i < count; i++) {
        if (processes[i].pid == pid) return 1;
    }
    return 0;
}

static void reclaim_dead_callers(uint32_t system) {
    for (uint32_t i = 0; i < BLOCKD_CLIENT_QUEUE_MAX; i++) {
        BlockClientQueue* queue = &g_client_queues[i];
        if (!queue->active || process_alive(system, queue->owner_pid)) continue;
        close_client_queue(queue);
        g_reclaimed_queues++;
    }
}

static BlockClientQueue* find_client_queue(uint64_t object_id) {
    for (uint32_t i = 0; i < BLOCKD_CLIENT_QUEUE_MAX; i++) {
        if (g_client_queues[i].active
            && g_client_queues[i].object_id == object_id) {
            return &g_client_queues[i];
        }
    }
    return NULL;
}

static int descriptor_valid(const BlockClientQueue* queue,
                            const NevaBlockDescriptorV1* descriptor) {
    if (!queue || !descriptor || descriptor->reserved0 != 0
        || descriptor->reserved1 != 0 || descriptor->reserved2 != 0
        || descriptor->request_id == 0
        || (descriptor->flags & ~NEVA_BLOCK_REQUEST_FLAGS_MASK) != 0) {
        return 0;
    }
    if (descriptor->opcode == NEVA_BLOCK_OP_FLUSH) {
        return descriptor->flags == 0 && descriptor->sector_count == 0
            && descriptor->data_offset == 0 && descriptor->data_length == 0;
    }
    if (descriptor->opcode != NEVA_BLOCK_OP_READ
        && descriptor->opcode != NEVA_BLOCK_OP_WRITE) {
        return 0;
    }
    uint64_t byte_length = (uint64_t)descriptor->sector_count * 512U;
    return (descriptor->opcode == NEVA_BLOCK_OP_WRITE
            || descriptor->flags == 0)
        && (descriptor->opcode != NEVA_BLOCK_OP_WRITE
            || (queue->flags & NEVA_BLOCK_QUEUE_FLAG_READ_ONLY) == 0)
        && descriptor->sector_count != 0
        && descriptor->sector_count <= queue->maximum_request_sectors
        && descriptor->start_sector < queue->sector_count
        && descriptor->sector_count
               <= queue->sector_count - descriptor->start_sector
        && descriptor->data_length == byte_length
        && descriptor->data_offset <= BLOCKD_CLIENT_DATA_BYTES
        && byte_length <= BLOCKD_CLIENT_DATA_BYTES - descriptor->data_offset;
}

static void process_descriptor(BlockDevice* device, BlockClientQueue* queue,
                               NevaBlockDescriptorV1* descriptor) {
    descriptor->transferred_bytes = 0;
    if (!descriptor_valid(queue, descriptor)) {
        descriptor->status = NEVA_BLOCK_STATUS_INVALID;
        return;
    }
    if (descriptor->opcode == NEVA_BLOCK_OP_FLUSH) {
        descriptor->status = device->flush_supported
            && submit(device, VIRTIO_BLK_T_FLUSH, 0, NULL) == 0
            ? NEVA_BLOCK_STATUS_OK : NEVA_BLOCK_STATUS_IO;
        return;
    }
    uint32_t virtio_type = descriptor->opcode == NEVA_BLOCK_OP_READ
        ? VIRTIO_BLK_T_IN : VIRTIO_BLK_T_OUT;
    uint8_t write_snapshot[BLOCKD_CLIENT_DATA_BYTES];
    if (descriptor->opcode == NEVA_BLOCK_OP_WRITE) {
        memcpy(write_snapshot, queue->data + descriptor->data_offset,
               descriptor->data_length);
    }
    for (uint32_t sector = 0; sector < descriptor->sector_count; sector++) {
        uint8_t* bytes = descriptor->opcode == NEVA_BLOCK_OP_WRITE
            ? write_snapshot + sector * 512U
            : queue->data + descriptor->data_offset + sector * 512U;
        if (submit(device, virtio_type,
                   queue->start_sector + descriptor->start_sector + sector,
                   bytes) < 0) {
            descriptor->status = NEVA_BLOCK_STATUS_IO;
            return;
        }
        descriptor->transferred_bytes += 512U;
    }
    if ((descriptor->flags & NEVA_BLOCK_REQUEST_FLAG_FUA) != 0
        && (!device->flush_supported
            || submit(device, VIRTIO_BLK_T_FLUSH, 0, NULL) < 0)) {
        descriptor->status = NEVA_BLOCK_STATUS_IO;
        return;
    }
    descriptor->status = NEVA_BLOCK_STATUS_OK;
}

static NevaStatus kick_client_queue(BlockDevice* device,
                                    BlockClientQueue* queue) {
    NevaBlockRingHeaderV1* ring = queue->ring;
    if (!ring || ring->magic != NEVA_BLOCK_RING_MAGIC
        || ring->version != NEVA_BLOCK_ABI_VERSION
        || ring->header_size != sizeof(*ring)
        || ring->descriptor_size != sizeof(NevaBlockDescriptorV1)
        || ring->queue_depth != queue->queue_depth
        || ring->flags != 0 || ring->reserved0 != 0
        || ring->reserved[0] != 0 || ring->reserved[1] != 0
        || ring->queue_generation != queue->generation
        || ring->volume_id != queue->volume_id) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    memory_barrier();
    uint32_t pending = ring->request_producer - ring->request_consumer;
    if (pending > ring->queue_depth
        || ring->completion_producer - ring->completion_consumer
               > ring->queue_depth) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaBlockDescriptorV1* descriptors =
        (NevaBlockDescriptorV1*)((uint8_t*)ring + sizeof(*ring));
    NevaBlockDescriptorV1 snapshots[NEVA_BLOCK_QUEUE_DEPTH_MAX];
    uint32_t base = ring->request_consumer;
    for (uint32_t i = 0; i < pending; i++) {
        snapshots[i] = descriptors[(base + i) % ring->queue_depth];
    }
    for (uint32_t i = 0; i < pending; i++) {
        int conflict = 0;
        for (uint32_t j = 0; j < pending; j++) {
            if (i == j) continue;
            const NevaBlockDescriptorV1* first = &snapshots[i];
            const NevaBlockDescriptorV1* second = &snapshots[j];
            if (first->request_id != 0
                && first->request_id == second->request_id) {
                conflict = 1;
                break;
            }
            if (first->opcode == NEVA_BLOCK_OP_FLUSH
                || second->opcode == NEVA_BLOCK_OP_FLUSH) {
                continue;
            }
            uint64_t first_end = (uint64_t)first->data_offset
                + first->data_length;
            uint64_t second_end = (uint64_t)second->data_offset
                + second->data_length;
            if (first->data_offset < second_end
                && second->data_offset < first_end) {
                conflict = 1;
                break;
            }
        }
        if (conflict) {
            snapshots[i].status = NEVA_BLOCK_STATUS_INVALID;
            snapshots[i].transferred_bytes = 0;
        } else {
            process_descriptor(device, queue, &snapshots[i]);
        }
        uint32_t index = (base + i) % ring->queue_depth;
        descriptors[index].status = snapshots[i].status;
        descriptors[index].transferred_bytes = snapshots[i].transferred_bytes;
        descriptors[index].completion_generation++;
        memory_barrier();
        ring->request_consumer++;
        ring->completion_producer++;
    }
    memory_barrier();
    return NEVA_STATUS_OK;
}

static NevaStatus serve_volume_open_queue(
    BlockDevice devices[BLOCKD_DEVICE_COUNT],
    uint32_t activation,
    const NevaServiceInvocation* call,
    uint32_t* reply_handle) {
    if (!call || !reply_handle
        || call->payload_length != sizeof(NevaBlockQueueOpenV1)
        || call->handle == NEVA_INVALID_HANDLE
        || call->second_handle == NEVA_INVALID_HANDLE) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaBlockQueueOpenV1* open =
        (NevaBlockQueueOpenV1*)(uintptr_t)call->arg0;
    if (open->magic != NEVA_BLOCK_QUEUE_OPEN_MAGIC
        || open->version != NEVA_BLOCK_ABI_VERSION
        || open->size != sizeof(*open)
        || open->request_ring_handle == 0 || open->data_region_handle == 0
        || open->request_ring_handle == open->data_region_handle
        || open->queue_depth == 0
        || open->queue_depth > NEVA_BLOCK_QUEUE_DEPTH_MAX
        || open->maximum_request_sectors == 0
        || open->maximum_request_sectors > BLOCKD_CLIENT_SECTORS_MAX
        || (open->flags & ~NEVA_BLOCK_QUEUE_FLAGS_MASK) != 0
        || open->reserved0 != 0 || open->reserved1 != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    BlockVolumeSpec volume;
    if (!volume_spec(devices, call->object_id, &volume)) {
        return NEVA_STATUS_STALE;
    }
    // Each exported volume has one bounded submission queue. Reopening it is
    // the recovery boundary after a supervised client exits without CLOSE.
    // Closing here also invalidates the old queue object ID before reuse.
    for (uint32_t i = 0; i < BLOCKD_CLIENT_QUEUE_MAX; i++) {
        if (g_client_queues[i].active
            && g_client_queues[i].volume_id == volume.id) {
            close_client_queue(&g_client_queues[i]);
        }
    }
    BlockClientQueue* queue = NULL;
    for (uint32_t i = 0; i < BLOCKD_CLIENT_QUEUE_MAX; i++) {
        if (!g_client_queues[i].active) {
            queue = &g_client_queues[i];
            break;
        }
    }
    if (!queue) return NEVA_STATUS_LIMIT_REACHED;
    uint32_t ring_handle = sys_handle_dup(
        call->handle, HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE);
    uint32_t data_handle = sys_handle_dup(
        call->second_handle, HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE);
    if (!ring_handle || !data_handle) {
        if (ring_handle) (void)sys_handle_close(ring_handle);
        if (data_handle) (void)sys_handle_close(data_handle);
        return NEVA_STATUS_NO_MEMORY;
    }
    void* ring_mapping = sys_shm_map(ring_handle);
    void* data_mapping = sys_shm_map(data_handle);
    if (!ring_mapping || ring_mapping == (void*)-1
        || !data_mapping || data_mapping == (void*)-1) {
        if (ring_mapping && ring_mapping != (void*)-1) {
            (void)sys_shm_unmap(ring_handle);
        }
        else (void)sys_handle_close(ring_handle);
        if (data_mapping && data_mapping != (void*)-1) {
            (void)sys_shm_unmap(data_handle);
        }
        else (void)sys_handle_close(data_handle);
        return NEVA_STATUS_BAD_HANDLE;
    }
    uint64_t object_id = g_next_queue_id++;
    if (object_id == 0) object_id = g_next_queue_id++;
    *queue = (BlockClientQueue){
        .active = 1,
        .ring_handle = ring_handle,
        .data_handle = data_handle,
        .generation = 1,
        .volume_generation = volume.device->reset_generation,
        .flags = open->flags,
        .queue_depth = open->queue_depth,
        .maximum_request_sectors = open->maximum_request_sectors,
        .object_id = object_id,
        .volume_id = volume.id,
        .device_index = volume.device_index,
        .owner_pid = call->caller_pid,
        .start_sector = volume.start_sector,
        .sector_count = volume.sector_count,
        .ring = (NevaBlockRingHeaderV1*)ring_mapping,
        .data = (uint8_t*)data_mapping,
    };
    memset(queue->ring, 0, 4096);
    *queue->ring = (NevaBlockRingHeaderV1){
        .magic = NEVA_BLOCK_RING_MAGIC,
        .version = NEVA_BLOCK_ABI_VERSION,
        .header_size = sizeof(NevaBlockRingHeaderV1),
        .descriptor_size = sizeof(NevaBlockDescriptorV1),
        .queue_depth = open->queue_depth,
        .queue_generation = queue->generation,
        .volume_id = volume.id,
    };
    NevaRemoteMintV2 mint = {
        .magic = NEVA_REMOTE_MINT_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(mint),
        .object_type = NEVA_OBJECT_TYPE_REMOTE_OBJECT,
        .interface_id = NEVA_BLOCK_QUEUE_INTERFACE_ID,
        .object_id = object_id,
    };
    // QUERY is method one and therefore bit zero, like all method masks.
    mint.rights = (1U << (BLOCK_QUEUE_RPC_QUERY - 1U))
        | (1U << (BLOCK_QUEUE_RPC_KICK - 1U))
        | (1U << (BLOCK_QUEUE_RPC_CLOSE - 1U));
    int64_t remote = (int64_t)sys_rpc(
        activation, SERVICE_PORT_RPC_MINT_REMOTE_V2,
        (uint64_t)(uintptr_t)&mint, sizeof(mint));
    if (remote <= 0 || remote > UINT32_MAX) {
        close_client_queue(queue);
        return NEVA_STATUS_NO_MEMORY;
    }
    *reply_handle = (uint32_t)remote;
    return NEVA_STATUS_OK;
}

static NevaStatus serve_block_call(
    BlockDevice devices[BLOCKD_DEVICE_COUNT],
    uint32_t activation,
    const NevaServiceInvocation* call,
    uint32_t* reply_handle) {
    if (!call || !devices || !reply_handle) return NEVA_STATUS_INVALID_ARGUMENT;
    if (call->object_type != NEVA_OBJECT_TYPE_REMOTE_OBJECT) {
        return NEVA_STATUS_BAD_HANDLE;
    }
    if (call->interface_id == NEVA_BLOCK_VOLUME_INTERFACE_ID) {
        BlockVolumeSpec volume;
        if (!volume_spec(devices, call->object_id, &volume)) {
            return NEVA_STATUS_STALE;
        }
        if (call->method == BLOCK_VOLUME_RPC_QUERY
            && call->payload_length == sizeof(NevaBlockVolumeInfoV1)) {
            NevaBlockVolumeInfoV1* info =
                (NevaBlockVolumeInfoV1*)(uintptr_t)call->arg0;
            *info = (NevaBlockVolumeInfoV1){
                .magic = NEVA_BLOCK_VOLUME_MAGIC,
                .version = NEVA_BLOCK_ABI_VERSION,
                .size = sizeof(*info),
                .volume_id = volume.id,
                .generation = volume.device->reset_generation,
                .flags = NEVA_BLOCK_VOLUME_FLAG_READ
                    | NEVA_BLOCK_VOLUME_FLAG_WRITE
                    | NEVA_BLOCK_VOLUME_FLAG_FLUSH,
                .logical_block_size = 512,
                .physical_block_size = 512,
                .sector_count = volume.sector_count,
                .maximum_request_sectors = BLOCKD_CLIENT_SECTORS_MAX,
                .maximum_queue_depth = NEVA_BLOCK_QUEUE_DEPTH_MAX,
            };
            return NEVA_STATUS_OK;
        }
        if (call->method == BLOCK_VOLUME_RPC_OPEN_QUEUE) {
            return serve_volume_open_queue(
                devices, activation, call, reply_handle);
        }
        if (call->method == BLOCK_VOLUME_RPC_FLUSH
            && call->payload_length == sizeof(NevaBlockFlushV1)) {
            NevaBlockFlushV1* flush =
                (NevaBlockFlushV1*)(uintptr_t)call->arg0;
            if (flush->magic != NEVA_BLOCK_FLUSH_MAGIC
                || flush->version != NEVA_BLOCK_ABI_VERSION
                || flush->size != sizeof(*flush)
                || flush->expected_volume_generation
                       != volume.device->reset_generation
                || flush->flags != 0 || flush->reserved != 0) {
                return NEVA_STATUS_INVALID_ARGUMENT;
            }
            if (volume.id == BLOCKD_VOLUME_ID
                && g_scratch_flush_calls++ == 0) {
                neva_println("B4_RESET_ACTIVE_IO: admitted");
                sys_sleep(100);
            }
            return volume.device->flush_supported
                && submit(volume.device, VIRTIO_BLK_T_FLUSH, 0, NULL) == 0
                ? NEVA_STATUS_OK : NEVA_STATUS_IO;
        }
        if (call->method == BLOCK_VOLUME_RPC_QUEUE_STATS
            && call->payload_length == sizeof(NevaBlockQueueStatsV1)) {
            reclaim_dead_callers(volume.device->system_handle);
            NevaBlockQueueStatsV1* stats =
                (NevaBlockQueueStatsV1*)(uintptr_t)call->arg0;
            *stats = (NevaBlockQueueStatsV1){
                .magic = NEVA_BLOCK_QUEUE_STATS_MAGIC,
                .version = NEVA_BLOCK_ABI_VERSION,
                .size = sizeof(*stats),
                .volume_id = volume.id,
                .volume_generation = volume.device->reset_generation,
                .reclaimed_queues = g_reclaimed_queues,
            };
            for (uint32_t i = 0; i < BLOCKD_CLIENT_QUEUE_MAX; i++) {
                const BlockClientQueue* queue = &g_client_queues[i];
                if (!queue->active || queue->volume_id != volume.id) continue;
                stats->active_queues++;
                stats->charged_bytes += 8192;
                stats->inflight_requests += (uint16_t)(
                    queue->ring->request_producer
                    - queue->ring->completion_consumer);
            }
            return NEVA_STATUS_OK;
        }
        return NEVA_STATUS_NOT_SUPPORTED;
    }
    if (call->interface_id != NEVA_BLOCK_QUEUE_INTERFACE_ID) {
        return NEVA_STATUS_BAD_HANDLE;
    }
    BlockClientQueue* queue = find_client_queue(call->object_id);
    if (!queue) return NEVA_STATUS_STALE;
    if (queue->volume_generation
        != devices[queue->device_index].reset_generation) {
        return NEVA_STATUS_STALE;
    }
    if (call->method == BLOCK_QUEUE_RPC_QUERY
        && call->payload_length == sizeof(NevaBlockQueueInfoV1)) {
        NevaBlockQueueInfoV1* info =
            (NevaBlockQueueInfoV1*)(uintptr_t)call->arg0;
        *info = (NevaBlockQueueInfoV1){
            .magic = NEVA_BLOCK_QUEUE_INFO_MAGIC,
            .version = NEVA_BLOCK_ABI_VERSION,
            .size = sizeof(*info),
            .volume_id = queue->volume_id,
            .volume_generation = queue->volume_generation,
            .queue_generation = queue->generation,
            .queue_depth = queue->ring->queue_depth,
            .inflight_requests = (uint16_t)(queue->ring->request_producer
                - queue->ring->completion_consumer),
            .maximum_request_sectors = queue->maximum_request_sectors,
            .flags = queue->flags,
            .charged_bytes = 8192,
        };
        return NEVA_STATUS_OK;
    }
    if (call->method == BLOCK_QUEUE_RPC_KICK && call->payload_length == 0) {
        return kick_client_queue(&devices[queue->device_index], queue);
    }
    if (call->method == BLOCK_QUEUE_RPC_CLOSE && call->payload_length == 0) {
        close_client_queue(queue);
        return NEVA_STATUS_OK;
    }
    return NEVA_STATUS_NOT_SUPPORTED;
}

void main(void) {
    static BlockDevice devices[BLOCKD_DEVICE_COUNT];
    if (NEVA_SILT_RAM) {
#if NEVA_SILT_RAM
        extern uint8_t silt_ram_start[], silt_ram_end[];
        devices[0].ram = silt_ram_start;
        devices[0].sector_count = (size_t)(silt_ram_end - silt_ram_start) / 512U;
        devices[0].flush_supported = 1;
        devices[0].reset_generation = 1;
        devices[0].system_handle = startup_handle("system", 0);
        if (!devices[0].sector_count || !devices[0].system_handle) sys_exit(1);
        neva_println("SILT_RAM_BLOCK: private volatile NevFS seed ready");
#endif
    } else if (NEVA_SILT_SD) {
        if (open_typed_device(&devices[0], 0) != 0) sys_exit(1);
        neva_println("SILT_SD_BLOCK: persistent NevFS partition ready");
    } else {
        for (uint32_t index = 0; index < BLOCKD_DEVICE_COUNT; index++) {
            int opened = open_typed_device(&devices[index], index);
            if (opened != 0) {
                neva_println(opened > 0
                    ? "B4_BLOCKD: waiting for complete device set"
                    : "B4_EL0_BLOCKD: FAIL");
                sys_exit(opened > 0 ? 0 : 1);
            }
        }
        if (self_test(&devices[BLOCKD_SCRATCH_DEVICE_INDEX]) < 0) {
            neva_println("B4_EL0_BLOCKD: FAIL");
            sys_exit(1);
        }
        neva_println("B4_EL0_BLOCKD: read/write/flush PASS");
    }
    uint32_t activation = startup_handle(
        "activation", NEVA_OBJECT_TYPE_SERVICE_PORT);
    if (!activation) {
        (void)fail_stage("activation-handle");
        sys_exit(1);
    }
    uint32_t binding = neva_activation_bind();
    if (!binding) {
        (void)fail_stage("activation-bind");
        sys_exit(1);
    }
    if (!notify_ready()) {
        (void)fail_stage("notify-ready");
        sys_exit(1);
    }
    while (1) {
        NevaServiceInvocation call = sys_service_recv(
            binding, NEVA_DEADLINE_INFINITE);
        if (call.status == NEVA_STATUS_WOULD_BLOCK) continue;
        if (call.status != NEVA_STATUS_OK) sys_exit(1);
        uint32_t reply_handle = NEVA_INVALID_HANDLE;
        NevaStatus status = serve_block_call(
            devices, activation, &call, &reply_handle);
        if (sys_service_reply(binding, call.invocation,
                              (uint64_t)(int64_t)status, reply_handle)
            != NEVA_STATUS_OK) {
            if (reply_handle) (void)sys_handle_close(reply_handle);
        }
    }
}
