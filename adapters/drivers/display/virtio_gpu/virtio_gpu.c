#include "libneva.h"

#include "device_abi.h"
#include "display_service.h"
#include "fbcon.h"
#include "logical_device.h"
#include "service.h"

#include <stddef.h>
#include <stdint.h>

#define INITD_CONTROL_READY 1U

#define VIRTIO_MAGIC 0x74726976U
#define VIRTIO_DEVICE_GPU 16U
#define VIRTIO_STATUS_ACKNOWLEDGE 1U
#define VIRTIO_STATUS_DRIVER 2U
#define VIRTIO_STATUS_DRIVER_OK 4U
#define VIRTIO_STATUS_FEATURES_OK 8U
#define VIRTIO_STATUS_FAILED 128U
#define VIRTIO_F_VERSION_1 (1ULL << 32)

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

#define VRING_DESC_F_NEXT 1U
#define VRING_DESC_F_WRITE 2U

#define VGPU_QUEUE_SIZE 16U
#define VGPU_CTRL_DMA_BYTES 65536U
#define VGPU_CTRL_DESC_OFFSET 0U
#define VGPU_CTRL_AVAIL_OFFSET 256U
#define VGPU_CTRL_USED_OFFSET 4096U
#define VGPU_CTRL_CMD_OFFSET 8192U
#define VGPU_CTRL_CMD1_OFFSET (VGPU_CTRL_CMD_OFFSET + 2048U)
#define VGPU_CTRL_RESP_OFFSET 16384U
#define VGPU_CTRL_RESP1_OFFSET (VGPU_CTRL_RESP_OFFSET + 2048U)

#define VGPU_MAX_FB_CHUNKS 12U
#define VGPU_MAX_WIDTH 1920U
#define VGPU_MAX_HEIGHT 1200U
#define VGPU_DEFAULT_WIDTH 1024U
#define VGPU_DEFAULT_HEIGHT 768U

#define VIRTIO_GPU_CMD_GET_DISPLAY_INFO 0x0100U
#define VIRTIO_GPU_CMD_RESOURCE_CREATE_2D 0x0101U
#define VIRTIO_GPU_CMD_SET_SCANOUT 0x0103U
#define VIRTIO_GPU_CMD_RESOURCE_FLUSH 0x0104U
#define VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D 0x0105U
#define VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING 0x0106U

#define VIRTIO_GPU_RESP_OK_NODATA 0x1100U
#define VIRTIO_GPU_RESP_OK_DISPLAY_INFO 0x1101U

#define VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM 2U
#define VIRTIO_GPU_RESOURCE_ID 1U

typedef struct {
    uint64_t address;
    uint32_t length;
    uint16_t flags;
    uint16_t next;
} VringDescriptor;

typedef struct {
    uint16_t flags;
    uint16_t index;
    uint16_t ring[VGPU_QUEUE_SIZE];
    uint16_t used_event;
} VringAvailable;

typedef struct {
    uint32_t id;
    uint32_t length;
} VringUsedElement;

typedef struct {
    uint16_t flags;
    uint16_t index;
    VringUsedElement ring[VGPU_QUEUE_SIZE];
    uint16_t available_event;
} VringUsed;

typedef struct {
    uint32_t type;
    uint32_t flags;
    uint64_t fence_id;
    uint32_t ctx_id;
    uint32_t padding;
} VirtioGpuCtrlHeader;

typedef struct {
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
} VirtioGpuRect;

typedef struct {
    VirtioGpuCtrlHeader header;
    struct {
        VirtioGpuRect r;
        uint32_t enabled;
        uint32_t flags;
    } pmodes[16];
} VirtioGpuRespDisplayInfo;

typedef struct {
    VirtioGpuCtrlHeader header;
    uint32_t resource_id;
    uint32_t format;
    uint32_t width;
    uint32_t height;
} VirtioGpuResourceCreate2D;

typedef struct {
    VirtioGpuCtrlHeader header;
    uint32_t resource_id;
    uint32_t nr_entries;
} VirtioGpuResourceAttachBacking;

typedef struct {
    uint64_t addr;
    uint32_t length;
    uint32_t padding;
} VirtioGpuMemEntry;

typedef struct {
    VirtioGpuCtrlHeader header;
    VirtioGpuRect rect;
    uint32_t scanout_id;
    uint32_t resource_id;
} VirtioGpuSetScanout;

typedef struct {
    VirtioGpuCtrlHeader header;
    VirtioGpuRect rect;
    uint64_t offset;
    uint32_t resource_id;
    uint32_t padding;
} VirtioGpuTransferToHost2D;

typedef struct {
    VirtioGpuCtrlHeader header;
    VirtioGpuRect rect;
    uint32_t resource_id;
    uint32_t padding;
} VirtioGpuResourceFlush;

typedef struct {
    uint32_t handle;
    uint8_t* cpu;
    uint64_t device_address;
    uint32_t byte_length;
    uint32_t sync_generation;
} GpuDmaChunk;

typedef struct {
    volatile uint32_t* registers;
    uint32_t device_handle;
    uint32_t system_handle;
    uint64_t counter_freq;
    uint32_t dma_domain;
    uint32_t irq_handle;
    uint32_t irq_event;
    uint32_t irq_generation;
    uint64_t irq_count;
    uint32_t reset_generation;
    uint32_t version;

    GpuDmaChunk ctrl_dma;
    uint16_t ctrl_available;
    uint16_t ctrl_used;

    GpuDmaChunk fb_chunks[VGPU_MAX_FB_CHUNKS];
    uint32_t fb_chunk_count;

    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint64_t fb_bytes;
    uint32_t fb_vmo;
    uint8_t* fb_cpu;
    uint32_t generation;
    uint64_t flush_count;

    uint32_t console_handle;
    uint32_t log_event;
    uint32_t wake_event;
    uint32_t stop_event;
    uint64_t log_offset;
    uint32_t fbcon_active;
    int watch_thread_started;
    Fbcon fbcon;
} VirtioGpuDevice;

static VirtioGpuDevice g_gpu;
static uint8_t g_fbcon_stack[8192] __attribute__((aligned(16)));

static uint32_t startup_handle(const char* name, uint32_t type) {
    NevaStartupHandleV1 record;
    if (neva_startup_find(name, &record) != NEVA_STATUS_OK
        || (type != 0 && record.object_type != type)) {
        return NEVA_INVALID_HANDLE;
    }
    return record.handle;
}

static int fail_stage(const char* stage) {
    neva_log_kv(NEVA_LOG_ERR, "DRV_VIRTIO_GPU: stage=", stage);
    return -1;
}

static uint32_t reg_read(const VirtioGpuDevice* dev, uint32_t offset) {
    return dev->registers[offset / sizeof(uint32_t)];
}

static void reg_write(VirtioGpuDevice* dev, uint32_t offset, uint32_t value) {
    dev->registers[offset / sizeof(uint32_t)] = value;
}

static int alloc_dma_chunk(VirtioGpuDevice* dev, uint32_t byte_length,
                           GpuDmaChunk* out) {
    NevaDmaAllocateV1 allocate = {
        .magic = NEVA_DMA_ALLOC_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(allocate),
        .byte_length = byte_length,
        .alignment = 4096U,
        .flags = NEVA_DMA_FLAGS_MASK,
    };
    int64_t buffer = (int64_t)sys_rpc(
        dev->dma_domain, DMA_DOMAIN_RPC_ALLOCATE,
        (uint64_t)(uintptr_t)&allocate, sizeof(allocate));
    if (buffer <= 0 || buffer > UINT32_MAX) return -1;

    NevaDmaBufferInfoV1 info;
    if ((NevaStatus)(int64_t)sys_rpc(
            (uint32_t)buffer, DMA_BUFFER_RPC_QUERY,
            (uint64_t)(uintptr_t)&info, sizeof(info)) != NEVA_STATUS_OK) {
        return -1;
    }
    int64_t cpu = (int64_t)sys_rpc(
        (uint32_t)buffer, DMA_BUFFER_RPC_MAP_CPU, 0, 0);
    if (cpu <= 0) return -1;

    *out = (GpuDmaChunk){
        .handle = (uint32_t)buffer,
        .cpu = (uint8_t*)(uintptr_t)cpu,
        .device_address = info.device_address,
        .byte_length = byte_length,
        .sync_generation = info.sync_generation,
    };
    return 0;
}

static void sync_dma_chunk(GpuDmaChunk* chunk, uint32_t offset, uint32_t len) {
    if (!chunk || !chunk->handle || len == 0) return;
    NevaDmaSyncV1 sync = {
        .magic = NEVA_DMA_SYNC_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(sync),
        .expected_generation = chunk->sync_generation,
        .offset = offset,
        .length = len,
        .flags = 0,
    };
    if ((NevaStatus)(int64_t)sys_rpc(
            chunk->handle, DMA_BUFFER_RPC_SYNC_FOR_DEVICE,
            (uint64_t)(uintptr_t)&sync, sizeof(sync)) == NEVA_STATUS_OK) {
        chunk->sync_generation++;
    }
}

static uint64_t virtio_gpu_now_ns(const VirtioGpuDevice* dev) {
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

static void complete_gpu_irq(VirtioGpuDevice* dev) {
    uint32_t status = reg_read(dev, VIRTIO_MMIO_INTERRUPT_STATUS);
    if (status) reg_write(dev, VIRTIO_MMIO_INTERRUPT_ACK, status);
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

static void ack_irq_if_pending(VirtioGpuDevice* dev) {
    if (!dev->irq_handle
        || sys_event_wait(dev->irq_event, 0, EVENT_WAIT_NONBLOCK) != NEVA_STATUS_OK) {
        return;
    }
    complete_gpu_irq(dev);
}

static int wait_for_ctrl_used(VirtioGpuDevice* dev, uint16_t min_delta) {
    VringUsed* used = (VringUsed*)(dev->ctrl_dma.cpu + VGPU_CTRL_USED_OFFSET);
    for (uint32_t spin = 0; spin < 256U; spin++) {
        neva_memory_barrier();
        if ((uint16_t)(used->index - dev->ctrl_used) >= min_delta) {
            if (dev->irq_handle
                && reg_read(dev, VIRTIO_MMIO_INTERRUPT_STATUS) != 0) {
                ack_irq_if_pending(dev);
            }
            return 0;
        }
    }
    if (dev->irq_handle) {
        for (uint32_t rounds = 0; rounds < 64U; rounds++) {
            uint64_t deadline = dev->system_handle
                ? (virtio_gpu_now_ns(dev) + 5000000000ULL)
                : NEVA_DEADLINE_INFINITE;
            NevaStatus st = sys_event_wait(dev->irq_event, deadline, 0);
            if (st != NEVA_STATUS_OK && st != NEVA_STATUS_TIMED_OUT) {
                return -1;
            }
            if (st == NEVA_STATUS_OK) {
                complete_gpu_irq(dev);
            }
            neva_memory_barrier();
            if ((uint16_t)(used->index - dev->ctrl_used) >= min_delta) {
                return 0;
            }
            if (st == NEVA_STATUS_TIMED_OUT) break;
        }
        return -1;
    }
    for (uint32_t spin = 0; spin < 2000000U; spin++) {
        neva_memory_barrier();
        if ((uint16_t)(used->index - dev->ctrl_used) >= min_delta) {
            return 0;
        }
        if ((spin & 0xFFU) == 0) sys_yield();
    }
    return -1;
}

static int send_ctrl_cmd(VirtioGpuDevice* dev, const void* cmd,
                         uint32_t cmd_len, void* resp, uint32_t resp_len) {
    if (!cmd || !resp || cmd_len == 0 || resp_len == 0
        || cmd_len > 4096U || resp_len > 4096U) {
        return -1;
    }
    uint8_t* dma_cmd = dev->ctrl_dma.cpu + VGPU_CTRL_CMD_OFFSET;
    uint8_t* dma_resp = dev->ctrl_dma.cpu + VGPU_CTRL_RESP_OFFSET;
    memcpy(dma_cmd, cmd, cmd_len);
    memset(dma_resp, 0, resp_len);
    sync_dma_chunk(&dev->ctrl_dma, VGPU_CTRL_CMD_OFFSET, cmd_len);

    VringDescriptor* desc = (VringDescriptor*)(
        dev->ctrl_dma.cpu + VGPU_CTRL_DESC_OFFSET);
    VringAvailable* avail = (VringAvailable*)(
        dev->ctrl_dma.cpu + VGPU_CTRL_AVAIL_OFFSET);
    VringUsed* used = (VringUsed*)(
        dev->ctrl_dma.cpu + VGPU_CTRL_USED_OFFSET);

    desc[0] = (VringDescriptor){
        .address = dev->ctrl_dma.device_address + VGPU_CTRL_CMD_OFFSET,
        .length = cmd_len,
        .flags = VRING_DESC_F_NEXT,
        .next = 1,
    };
    desc[1] = (VringDescriptor){
        .address = dev->ctrl_dma.device_address + VGPU_CTRL_RESP_OFFSET,
        .length = resp_len,
        .flags = VRING_DESC_F_WRITE,
        .next = 0,
    };
    avail->ring[dev->ctrl_available % VGPU_QUEUE_SIZE] = 0;
    neva_memory_barrier();
    dev->ctrl_available++;
    avail->index = dev->ctrl_available;
    neva_memory_barrier();
    reg_write(dev, VIRTIO_MMIO_QUEUE_NOTIFY, 0);

    if (wait_for_ctrl_used(dev, 1U) < 0) return -1;
    dev->ctrl_used = used->index;
    memcpy(resp, dma_resp, resp_len);
    return 0;
}

static int send_ctrl_cmd_pair(VirtioGpuDevice* dev,
                              const void* cmd0, uint32_t cmd0_len,
                              void* resp0, uint32_t resp0_len,
                              const void* cmd1, uint32_t cmd1_len,
                              void* resp1, uint32_t resp1_len) {
    if (!cmd0 || !resp0 || !cmd1 || !resp1
        || cmd0_len == 0 || resp0_len == 0 || cmd1_len == 0 || resp1_len == 0
        || cmd0_len > 2048U || resp0_len > 2048U
        || cmd1_len > 2048U || resp1_len > 2048U) {
        return -1;
    }
    uint8_t* dma_cmd0 = dev->ctrl_dma.cpu + VGPU_CTRL_CMD_OFFSET;
    uint8_t* dma_cmd1 = dev->ctrl_dma.cpu + VGPU_CTRL_CMD1_OFFSET;
    uint8_t* dma_resp0 = dev->ctrl_dma.cpu + VGPU_CTRL_RESP_OFFSET;
    uint8_t* dma_resp1 = dev->ctrl_dma.cpu + VGPU_CTRL_RESP1_OFFSET;
    memcpy(dma_cmd0, cmd0, cmd0_len);
    memcpy(dma_cmd1, cmd1, cmd1_len);
    memset(dma_resp0, 0, resp0_len);
    memset(dma_resp1, 0, resp1_len);
    sync_dma_chunk(&dev->ctrl_dma, VGPU_CTRL_CMD_OFFSET,
                   (VGPU_CTRL_CMD1_OFFSET - VGPU_CTRL_CMD_OFFSET) + cmd1_len);

    VringDescriptor* desc = (VringDescriptor*)(
        dev->ctrl_dma.cpu + VGPU_CTRL_DESC_OFFSET);
    VringAvailable* avail = (VringAvailable*)(
        dev->ctrl_dma.cpu + VGPU_CTRL_AVAIL_OFFSET);
    VringUsed* used = (VringUsed*)(
        dev->ctrl_dma.cpu + VGPU_CTRL_USED_OFFSET);

    desc[0] = (VringDescriptor){
        .address = dev->ctrl_dma.device_address + VGPU_CTRL_CMD_OFFSET,
        .length = cmd0_len,
        .flags = VRING_DESC_F_NEXT,
        .next = 1,
    };
    desc[1] = (VringDescriptor){
        .address = dev->ctrl_dma.device_address + VGPU_CTRL_RESP_OFFSET,
        .length = resp0_len,
        .flags = VRING_DESC_F_WRITE,
        .next = 0,
    };
    desc[2] = (VringDescriptor){
        .address = dev->ctrl_dma.device_address + VGPU_CTRL_CMD1_OFFSET,
        .length = cmd1_len,
        .flags = VRING_DESC_F_NEXT,
        .next = 3,
    };
    desc[3] = (VringDescriptor){
        .address = dev->ctrl_dma.device_address + VGPU_CTRL_RESP1_OFFSET,
        .length = resp1_len,
        .flags = VRING_DESC_F_WRITE,
        .next = 0,
    };
    avail->ring[dev->ctrl_available % VGPU_QUEUE_SIZE] = 0;
    avail->ring[(dev->ctrl_available + 1U) % VGPU_QUEUE_SIZE] = 2;
    neva_memory_barrier();
    dev->ctrl_available += 2U;
    avail->index = dev->ctrl_available;
    neva_memory_barrier();
    reg_write(dev, VIRTIO_MMIO_QUEUE_NOTIFY, 0);

    if (wait_for_ctrl_used(dev, 2U) < 0) return -1;
    dev->ctrl_used = used->index;
    memcpy(resp0, dma_resp0, resp0_len);
    memcpy(resp1, dma_resp1, resp1_len);
    return 0;
}

static int open_device_resources(VirtioGpuDevice* dev) {
    dev->device_handle = startup_handle("device", NEVA_OBJECT_TYPE_DEVICE);
    if (!dev->device_handle) return fail_stage("device-handle");
    dev->system_handle = startup_handle("system", NEVA_OBJECT_SYSTEM);
    if (dev->system_handle) {
        dev->counter_freq = sys_rpc(
            dev->system_handle, SYSTEM_RPC_COUNTER_FREQUENCY, 0, 0);
    }

    NevaDeviceInfoV1 device_info;
    if ((NevaStatus)(int64_t)sys_rpc(
            dev->device_handle, DEVICE_RPC_QUERY,
            (uint64_t)(uintptr_t)&device_info, sizeof(device_info))
            != NEVA_STATUS_OK
        || device_info.device_class != NEVA_DEVICE_DISPLAY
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
        .maximum_buffers = 1U + VGPU_MAX_FB_CHUNKS,
        .maximum_bytes = VGPU_CTRL_DMA_BYTES
            + (uint64_t)VGPU_MAX_FB_CHUNKS * NEVA_DMA_BUFFER_MAX_BYTES,
    };
    int64_t domain = (int64_t)sys_rpc(
        dev->device_handle, DEVICE_RPC_OPEN_DMA_DOMAIN,
        (uint64_t)(uintptr_t)&create, sizeof(create));
    if (domain <= 0 || domain > UINT32_MAX) return fail_stage("dma-domain");
    dev->dma_domain = (uint32_t)domain;

    if (alloc_dma_chunk(dev, VGPU_CTRL_DMA_BYTES, &dev->ctrl_dma) < 0) {
        return fail_stage("ctrl-dma");
    }
    return 0;
}

static int setup_queue0(VirtioGpuDevice* dev) {
    reg_write(dev, VIRTIO_MMIO_QUEUE_SEL, 0);
    if (reg_read(dev, VIRTIO_MMIO_QUEUE_NUM_MAX) < VGPU_QUEUE_SIZE) return -1;
    reg_write(dev, VIRTIO_MMIO_QUEUE_NUM, VGPU_QUEUE_SIZE);
    uint64_t desc = dev->ctrl_dma.device_address + VGPU_CTRL_DESC_OFFSET;
    uint64_t avail = dev->ctrl_dma.device_address + VGPU_CTRL_AVAIL_OFFSET;
    uint64_t used = dev->ctrl_dma.device_address + VGPU_CTRL_USED_OFFSET;
    if (dev->version == 1U) {
        reg_write(dev, VIRTIO_MMIO_GUEST_PAGE_SIZE, 4096U);
        reg_write(dev, VIRTIO_MMIO_QUEUE_ALIGN, 4096U);
        reg_write(dev, VIRTIO_MMIO_QUEUE_PFN,
                  (uint32_t)(dev->ctrl_dma.device_address >> 12));
    } else {
        reg_write(dev, VIRTIO_MMIO_QUEUE_DESC_LOW, (uint32_t)desc);
        reg_write(dev, VIRTIO_MMIO_QUEUE_DESC_HIGH, (uint32_t)(desc >> 32));
        reg_write(dev, VIRTIO_MMIO_QUEUE_AVAIL_LOW, (uint32_t)avail);
        reg_write(dev, VIRTIO_MMIO_QUEUE_AVAIL_HIGH, (uint32_t)(avail >> 32));
        reg_write(dev, VIRTIO_MMIO_QUEUE_USED_LOW, (uint32_t)used);
        reg_write(dev, VIRTIO_MMIO_QUEUE_USED_HIGH, (uint32_t)(used >> 32));
        reg_write(dev, VIRTIO_MMIO_QUEUE_READY, 1U);
    }
    return 0;
}

static void copy_fb_span(VirtioGpuDevice* dev, uint64_t fb_off, uint32_t rem,
                         uint32_t dirty_min[VGPU_MAX_FB_CHUNKS],
                         uint32_t dirty_max[VGPU_MAX_FB_CHUNKS]) {
    const uint8_t* src = dev->fb_cpu + fb_off;
    while (rem > 0) {
        uint32_t chunk_idx = (uint32_t)(fb_off / NEVA_DMA_BUFFER_MAX_BYTES);
        uint32_t chunk_off = (uint32_t)(fb_off % NEVA_DMA_BUFFER_MAX_BYTES);
        if (chunk_idx >= dev->fb_chunk_count) break;
        uint32_t avail = dev->fb_chunks[chunk_idx].byte_length - chunk_off;
        uint32_t take = rem < avail ? rem : avail;
        memcpy(dev->fb_chunks[chunk_idx].cpu + chunk_off, src, take);
        if (chunk_off < dirty_min[chunk_idx]) {
            dirty_min[chunk_idx] = chunk_off;
        }
        if (chunk_off + take > dirty_max[chunk_idx]) {
            dirty_max[chunk_idx] = chunk_off + take;
        }
        src += take;
        fb_off += take;
        rem -= take;
    }
}

static int copy_dirty_to_dma_and_flush(VirtioGpuDevice* dev, uint32_t x,
                                       uint32_t y, uint32_t w, uint32_t h) {
    if (x >= dev->width || y >= dev->height || w == 0 || h == 0) return 0;
    if (w > dev->width - x) w = dev->width - x;
    if (h > dev->height - y) h = dev->height - y;

    uint32_t dirty_min[VGPU_MAX_FB_CHUNKS];
    uint32_t dirty_max[VGPU_MAX_FB_CHUNKS];
    for (uint32_t i = 0; i < VGPU_MAX_FB_CHUNKS; i++) {
        dirty_min[i] = UINT32_MAX;
        dirty_max[i] = 0U;
    }

    if (x == 0 && w == dev->width) {
        uint64_t fb_off = (uint64_t)y * dev->stride;
        copy_fb_span(dev, fb_off, h * dev->stride, dirty_min, dirty_max);
    } else {
        uint32_t row_bytes = w * 4U;
        for (uint32_t row = 0; row < h; row++) {
            uint64_t fb_off = (uint64_t)(y + row) * dev->stride
                + (uint64_t)x * 4U;
            copy_fb_span(dev, fb_off, row_bytes, dirty_min, dirty_max);
        }
    }
    for (uint32_t i = 0; i < dev->fb_chunk_count; i++) {
        if (dirty_max[i] > dirty_min[i]) {
            sync_dma_chunk(&dev->fb_chunks[i], dirty_min[i],
                           dirty_max[i] - dirty_min[i]);
        }
    }

    VirtioGpuTransferToHost2D xfer = {
        .header = { .type = VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D },
        .rect = { .x = x, .y = y, .width = w, .height = h },
        .offset = (uint64_t)y * dev->stride + (uint64_t)x * 4U,
        .resource_id = VIRTIO_GPU_RESOURCE_ID,
    };
    VirtioGpuResourceFlush flush = {
        .header = { .type = VIRTIO_GPU_CMD_RESOURCE_FLUSH },
        .rect = { .x = x, .y = y, .width = w, .height = h },
        .resource_id = VIRTIO_GPU_RESOURCE_ID,
    };
    VirtioGpuCtrlHeader resp0 = {0};
    VirtioGpuCtrlHeader resp1 = {0};
    if (send_ctrl_cmd_pair(dev, &xfer, sizeof(xfer), &resp0, sizeof(resp0),
                           &flush, sizeof(flush), &resp1, sizeof(resp1)) < 0
        || resp0.type != VIRTIO_GPU_RESP_OK_NODATA
        || resp1.type != VIRTIO_GPU_RESP_OK_NODATA) {
        return -1;
    }
    dev->flush_count++;
    return 0;
}

static int setup_device(VirtioGpuDevice* dev) {
    if (reg_read(dev, VIRTIO_MMIO_MAGIC_VALUE) != VIRTIO_MAGIC
        || reg_read(dev, VIRTIO_MMIO_DEVICE_ID) != VIRTIO_DEVICE_GPU) {
        return fail_stage("magic");
    }
    dev->version = reg_read(dev, VIRTIO_MMIO_VERSION);
    if (dev->version != 1U && dev->version != 2U) return fail_stage("version");

    reg_write(dev, VIRTIO_MMIO_STATUS, 0U);
    reg_write(dev, VIRTIO_MMIO_STATUS,
              VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER);

    reg_write(dev, VIRTIO_MMIO_DEVICE_FEATURES_SEL, 0U);
    (void)reg_read(dev, VIRTIO_MMIO_DEVICE_FEATURES);
    uint64_t accepted = 0ULL;
    if (dev->version == 2U) {
        reg_write(dev, VIRTIO_MMIO_DEVICE_FEATURES_SEL, 1U);
        uint64_t high = reg_read(dev, VIRTIO_MMIO_DEVICE_FEATURES);
        if ((high & 1ULL) != 0) accepted |= VIRTIO_F_VERSION_1;
    }
    reg_write(dev, VIRTIO_MMIO_DRIVER_FEATURES_SEL, 0U);
    reg_write(dev, VIRTIO_MMIO_DRIVER_FEATURES, (uint32_t)accepted);
    if (dev->version == 2U) {
        reg_write(dev, VIRTIO_MMIO_DRIVER_FEATURES_SEL, 1U);
        reg_write(dev, VIRTIO_MMIO_DRIVER_FEATURES, (uint32_t)(accepted >> 32));
        reg_write(dev, VIRTIO_MMIO_STATUS,
                  VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER
                      | VIRTIO_STATUS_FEATURES_OK);
        if ((reg_read(dev, VIRTIO_MMIO_STATUS) & VIRTIO_STATUS_FEATURES_OK)
            == 0) {
            reg_write(dev, VIRTIO_MMIO_STATUS, VIRTIO_STATUS_FAILED);
            return fail_stage("features");
        }
    }

    if (setup_queue0(dev) < 0) return fail_stage("queue0");
    reg_write(dev, VIRTIO_MMIO_STATUS,
              VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER
                  | VIRTIO_STATUS_FEATURES_OK | VIRTIO_STATUS_DRIVER_OK);

    VirtioGpuCtrlHeader info_cmd = {
        .type = VIRTIO_GPU_CMD_GET_DISPLAY_INFO,
    };
    VirtioGpuRespDisplayInfo info_resp = {0};
    if (send_ctrl_cmd(dev, &info_cmd, sizeof(info_cmd),
                      &info_resp, sizeof(info_resp)) < 0
        || info_resp.header.type != VIRTIO_GPU_RESP_OK_DISPLAY_INFO) {
        return fail_stage("get-display-info");
    }

    uint32_t w = info_resp.pmodes[0].enabled ? info_resp.pmodes[0].r.width : 0U;
    uint32_t h = info_resp.pmodes[0].enabled ? info_resp.pmodes[0].r.height : 0U;
    if (w == 0U || h == 0U) {
        w = VGPU_DEFAULT_WIDTH;
        h = VGPU_DEFAULT_HEIGHT;
    }
    if (w > VGPU_MAX_WIDTH) w = VGPU_MAX_WIDTH;
    if (h > VGPU_MAX_HEIGHT) h = VGPU_MAX_HEIGHT;

    dev->width = w;
    dev->height = h;
    dev->stride = w * 4U;
    uint64_t raw_bytes = (uint64_t)dev->stride * dev->height;
    dev->fb_bytes = (raw_bytes + 4095ULL) & ~4095ULL;
    dev->generation = 1U;

    uint64_t remaining = dev->fb_bytes;
    while (remaining > 0) {
        if (dev->fb_chunk_count >= VGPU_MAX_FB_CHUNKS) {
            return fail_stage("fb-chunks");
        }
        uint32_t chunk_len = remaining > NEVA_DMA_BUFFER_MAX_BYTES
            ? NEVA_DMA_BUFFER_MAX_BYTES : (uint32_t)remaining;
        if (alloc_dma_chunk(dev, chunk_len,
                            &dev->fb_chunks[dev->fb_chunk_count]) < 0) {
            return fail_stage("fb-dma");
        }
        dev->fb_chunk_count++;
        remaining -= chunk_len;
    }

    int64_t vmo = sys_vmo_create_anonymous(
        dev->fb_bytes, VM_PROT_READ | VM_PROT_WRITE, 0);
    if (vmo <= 0 || vmo > UINT32_MAX) return fail_stage("fb-vmo");
    dev->fb_vmo = (uint32_t)vmo;
    void* mapped = sys_mmap(0, dev->fb_bytes, VM_PROT_READ | VM_PROT_WRITE,
                            VM_MAP_SHARED | VM_MAP_DONTFORK, dev->fb_vmo, 0);
    if (!mapped || mapped == (void*)(intptr_t)-1) {
        return fail_stage("fb-mmap");
    }
    dev->fb_cpu = (uint8_t*)mapped;

    uint32_t* pixels = (uint32_t*)dev->fb_cpu;
    uint64_t px_count = (uint64_t)dev->width * dev->height;
    for (uint64_t i = 0; i < px_count; i++) {
        pixels[i] = 0xFF10141AU;
    }

    VirtioGpuResourceCreate2D create2d = {
        .header = { .type = VIRTIO_GPU_CMD_RESOURCE_CREATE_2D },
        .resource_id = VIRTIO_GPU_RESOURCE_ID,
        .format = VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM,
        .width = dev->width,
        .height = dev->height,
    };
    VirtioGpuCtrlHeader resp = {0};
    if (send_ctrl_cmd(dev, &create2d, sizeof(create2d),
                      &resp, sizeof(resp)) < 0
        || resp.type != VIRTIO_GPU_RESP_OK_NODATA) {
        return fail_stage("create-2d");
    }

    struct {
        VirtioGpuResourceAttachBacking hdr;
        VirtioGpuMemEntry entries[VGPU_MAX_FB_CHUNKS];
    } attach = {
        .hdr = {
            .header = { .type = VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING },
            .resource_id = VIRTIO_GPU_RESOURCE_ID,
            .nr_entries = dev->fb_chunk_count,
        },
    };
    for (uint32_t i = 0; i < dev->fb_chunk_count; i++) {
        attach.entries[i] = (VirtioGpuMemEntry){
            .addr = dev->fb_chunks[i].device_address,
            .length = dev->fb_chunks[i].byte_length,
        };
    }
    uint32_t attach_len = (uint32_t)(
        sizeof(attach.hdr) + dev->fb_chunk_count * sizeof(VirtioGpuMemEntry));
    memset(&resp, 0, sizeof(resp));
    if (send_ctrl_cmd(dev, &attach, attach_len, &resp, sizeof(resp)) < 0
        || resp.type != VIRTIO_GPU_RESP_OK_NODATA) {
        return fail_stage("attach-backing");
    }

    VirtioGpuSetScanout scanout = {
        .header = { .type = VIRTIO_GPU_CMD_SET_SCANOUT },
        .rect = { .x = 0, .y = 0, .width = dev->width, .height = dev->height },
        .scanout_id = 0,
        .resource_id = VIRTIO_GPU_RESOURCE_ID,
    };
    memset(&resp, 0, sizeof(resp));
    if (send_ctrl_cmd(dev, &scanout, sizeof(scanout),
                      &resp, sizeof(resp)) < 0
        || resp.type != VIRTIO_GPU_RESP_OK_NODATA) {
        return fail_stage("set-scanout");
    }

    if (copy_dirty_to_dma_and_flush(dev, 0, 0, dev->width, dev->height) < 0) {
        return fail_stage("initial-flush");
    }
    return 0;
}

static int notify_ready(void) {
    uint32_t control = startup_handle(
        "control", NEVA_OBJECT_TYPE_REMOTE_OBJECT);
    if (!control) return 1;
    const NevaStartupInfoV1* startup =
        (const NevaStartupInfoV1*)(uintptr_t)USER_STARTUP_INFO_BASE;
    NevaServiceResult res = sys_service_call(
        control, INITD_CONTROL_READY, startup->unit_id,
        startup->instance_generation, 0, 0, NEVA_DEADLINE_INFINITE);
    return res.status == NEVA_STATUS_OK;
}

static void fill_display_info(const VirtioGpuDevice* dev,
                              NevaDisplayInfoV1* out) {
    *out = (NevaDisplayInfoV1){
        .magic = NEVA_DISPLAY_INFO_MAGIC,
        .version = NEVA_DISPLAY_SERVICE_ABI_VERSION,
        .size = sizeof(*out),
        .width = dev->width,
        .height = dev->height,
        .stride = dev->stride,
        .format = NEVA_PIXEL_FORMAT_XRGB8888,
        .fb_bytes = dev->fb_bytes,
        .generation = dev->generation,
        .flags = 0,
        .flush_count = dev->flush_count,
    };
}

static NevaStatus serve_call(VirtioGpuDevice* dev,
                             const NevaServiceInvocation* call,
                             uint32_t* out_handle) {
    *out_handle = NEVA_INVALID_HANDLE;
    if (call->interface_id == NEVA_LOGICAL_DEVICE_INTERFACE_ID
        && call->method == LDEV_RPC_QUERY) {
        if (call->payload_length != sizeof(NevaLogicalDeviceInfoV1)) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaLogicalDeviceInfoV1 info = {
            .magic = NEVA_LOGICAL_DEVICE_INFO_MAGIC,
            .version = NEVA_LOGICAL_DEVICE_ABI_VERSION,
            .size = sizeof(info),
            .name = "disp0",
            .logical_id = 1ULL,
            .interface_id = NEVA_DISPLAY_DRIVER_INTERFACE_ID,
            .capabilities = NEVA_DISPLAY_CAP_FRAMEBUFFER,
            .device_class = NEVA_DEVICE_DISPLAY,
            .state = NEVA_LDEV_STATE_ONLINE,
            .generation = dev->generation,
        };
        memcpy((void*)(uintptr_t)call->arg0, &info, sizeof(info));
        return NEVA_STATUS_OK;
    }
    if (call->method == DISPLAY_DRIVER_RPC_QUERY) {
        if (call->payload_length != sizeof(NevaDisplayInfoV1)) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaDisplayInfoV1 info;
        fill_display_info(dev, &info);
        memcpy((void*)(uintptr_t)call->arg0, &info, sizeof(info));
        return NEVA_STATUS_OK;
    }
    if (call->method == DISPLAY_DRIVER_RPC_OPEN_FB) {
        if (call->payload_length != sizeof(NevaDisplayInfoV1)) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        uint32_t dup = sys_handle_dup(
            dev->fb_vmo,
            HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
                | HANDLE_RIGHT_RPC | HANDLE_RIGHT_TRANSFER);
        if (!dup) return NEVA_STATUS_BAD_HANDLE;
        NevaDisplayInfoV1 info;
        fill_display_info(dev, &info);
        memcpy((void*)(uintptr_t)call->arg0, &info, sizeof(info));
        *out_handle = dup;
        return NEVA_STATUS_OK;
    }
    if (call->method == DISPLAY_DRIVER_RPC_FLUSH) {
        if (call->payload_length != sizeof(NevaDisplayFlushV1)) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        const NevaDisplayFlushV1* req =
            (const NevaDisplayFlushV1*)(uintptr_t)call->arg0;
        if (req->magic != NEVA_DISPLAY_FLUSH_MAGIC
            || req->version != NEVA_DISPLAY_SERVICE_ABI_VERSION
            || req->size != sizeof(*req)
            || req->generation != dev->generation) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        if (__atomic_load_n(&dev->fbcon_active, __ATOMIC_ACQUIRE) != 0U) {
            __atomic_store_n(&dev->fbcon_active, 0U, __ATOMIC_RELEASE);
            if (dev->stop_event) (void)sys_event_signal(dev->stop_event, 1);
        }
        if (copy_dirty_to_dma_and_flush(dev, req->x, req->y,
                                        req->width, req->height) < 0) {
            return NEVA_STATUS_IO;
        }
        return NEVA_STATUS_OK;
    }
    return NEVA_STATUS_NOT_SUPPORTED;
}

static void fbcon_watch_thread(uint64_t arg) {
    VirtioGpuDevice* dev = (VirtioGpuDevice*)(uintptr_t)arg;
    uint32_t handles[2] = { dev->stop_event, dev->log_event };
    while (__atomic_load_n(&dev->fbcon_active, __ATOMIC_ACQUIRE) != 0U) {
        NevaStatus st = sys_event_wait_any(
            handles, 2U, NEVA_DEADLINE_INFINITE, 0);
        if (__atomic_load_n(&dev->fbcon_active, __ATOMIC_ACQUIRE) == 0U) break;
        if (st == NEVA_STATUS_OK) {
            if (dev->wake_event) (void)sys_event_signal(dev->wake_event, 1);
        } else if (st != NEVA_STATUS_INTERRUPTED
                   && st != NEVA_STATUS_WOULD_BLOCK) {
            break;
        }
    }
    sys_thread_exit(0, 0, 0);
}

static uint32_t bind_port_with_event(uint32_t receive_event) {
    uint32_t port = startup_handle("activation", NEVA_OBJECT_TYPE_SERVICE_PORT);
    uint32_t domain = startup_handle("domain", NEVA_OBJECT_TYPE_SERVICE_DOMAIN);
    NevaServicePortInfoV1 info;
    if (!port || !domain
        || (NevaStatus)(int64_t)sys_rpc(
               port, SERVICE_PORT_RPC_QUERY,
               (uint64_t)(uintptr_t)&info, sizeof(info)) != NEVA_STATUS_OK) {
        return NEVA_INVALID_HANDLE;
    }
    NevaServicePortBindV1 bind = {
        .magic = NEVA_SERVICE_BIND_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(bind),
        .expected_generation = info.generation,
        .domain_handle = domain,
        .receive_event_handle = receive_event,
    };
    int64_t binding = (int64_t)sys_rpc(
        port, SERVICE_PORT_RPC_BIND, (uint64_t)(uintptr_t)&bind, sizeof(bind));
    return (binding > 0 && binding <= UINT32_MAX) ? (uint32_t)binding
                                                  : NEVA_INVALID_HANDLE;
}

static void drain_console_and_flush(VirtioGpuDevice* dev) {
    if (__atomic_load_n(&dev->fbcon_active, __ATOMIC_ACQUIRE) == 0U
        || !dev->console_handle) {
        return;
    }
    char buf[512];
    for (uint32_t pass = 0; pass < 128U; pass++) {
        int64_t n = (int64_t)sys_rpc5(
            dev->console_handle, CONSOLE_RPC_READ_OUTPUT,
            (uint64_t)(uintptr_t)buf, sizeof(buf), dev->log_offset);
        if (n <= 0) break;
        dev->log_offset += (uint64_t)n;
        fbcon_write(&dev->fbcon, buf, (size_t)n);
        if ((size_t)n < sizeof(buf)) break;
    }
    uint32_t dirty_y = 0;
    uint32_t dirty_h = 0;
    fbcon_render_dirty(&dev->fbcon, &dirty_y, &dirty_h);
    if (dirty_h > 0
        && __atomic_load_n(&dev->fbcon_active, __ATOMIC_ACQUIRE) != 0U) {
        (void)copy_dirty_to_dma_and_flush(
            dev, 0, dirty_y, dev->width, dirty_h);
    }
}

static void fbcon_start(VirtioGpuDevice* dev) {
    dev->console_handle = startup_handle("console", 0);
    if (!dev->console_handle) return;
    fbcon_init(&dev->fbcon, (uint32_t*)dev->fb_cpu,
               dev->width, dev->height, dev->stride);

    int64_t log_ev = (int64_t)sys_rpc(
        dev->console_handle, CONSOLE_RPC_DUP_OUTPUT_EVENT, 0, 0);
    int64_t wake_ev = sys_event_create(0, 1);
    int64_t stop_ev = sys_event_create(0, 1);
    if (log_ev <= 0 || log_ev > UINT32_MAX
        || wake_ev <= 0 || wake_ev > UINT32_MAX
        || stop_ev <= 0 || stop_ev > UINT32_MAX) {
        if (log_ev > 0 && log_ev <= UINT32_MAX) (void)sys_handle_close((uint32_t)log_ev);
        if (wake_ev > 0 && wake_ev <= UINT32_MAX) (void)sys_handle_close((uint32_t)wake_ev);
        if (stop_ev > 0 && stop_ev <= UINT32_MAX) (void)sys_handle_close((uint32_t)stop_ev);
        return;
    }
    dev->log_event = (uint32_t)log_ev;
    dev->wake_event = (uint32_t)wake_ev;
    dev->stop_event = (uint32_t)stop_ev;
    __atomic_store_n(&dev->fbcon_active, 1U, __ATOMIC_RELEASE);

    drain_console_and_flush(dev);

    NevaThreadCreateV1 watch_req = {
        .magic = NEVA_THREAD_CREATE_MAGIC,
        .version = NEVA_THREAD_CREATE_VERSION,
        .size = sizeof(watch_req),
        .entry = (uint64_t)(uintptr_t)fbcon_watch_thread,
        .stack = (uint64_t)(uintptr_t)(g_fbcon_stack + sizeof(g_fbcon_stack)),
        .arg = (uint64_t)(uintptr_t)dev,
    };
    if (sys_thread_create(&watch_req) > 0) {
        dev->watch_thread_started = 1;
    }
}

void main(void) {
    if (open_device_resources(&g_gpu) < 0 || setup_device(&g_gpu) < 0) {
        sys_exit(1);
    }
    fbcon_start(&g_gpu);
    uint32_t binding = g_gpu.wake_event
        ? bind_port_with_event(g_gpu.wake_event) : NEVA_INVALID_HANDLE;
    if (!binding) binding = neva_activation_bind();
    if (!binding || !notify_ready()) sys_exit(1);
    neva_log_ok("DRV_VIRTIO_GPU: ready");
    drain_console_and_flush(&g_gpu);

    while (1) {
        drain_console_and_flush(&g_gpu);
        NevaServiceInvocation call = sys_service_recv_or_wake(
            binding, NEVA_DEADLINE_INFINITE);
        if (call.status == NEVA_STATUS_WOULD_BLOCK
            || call.status == NEVA_STATUS_TIMED_OUT
            || call.status == NEVA_STATUS_CANCELLED) {
            continue;
        }
        if (call.status != NEVA_STATUS_OK) sys_exit(1);
        uint32_t reply_handle = NEVA_INVALID_HANDLE;
        NevaStatus status = serve_call(&g_gpu, &call, &reply_handle);
        if (sys_service_reply(binding, call.invocation,
                              (uint64_t)(int64_t)status, reply_handle)
            != NEVA_STATUS_OK) {
            if (reply_handle) (void)sys_handle_close(reply_handle);
            sys_exit(1);
        }
    }
}
