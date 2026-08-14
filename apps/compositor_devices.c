#include "compositor_devices.h"

#include "device_abi.h"

#define VIRTIO_MAGIC 0x74726976U
#define VIRTIO_DEVICE_GPU 16U
#define VIRTIO_DEVICE_INPUT 18U
#define VIRTIO_STATUS_ACKNOWLEDGE 1U
#define VIRTIO_STATUS_DRIVER 2U
#define VIRTIO_STATUS_DRIVER_OK 4U
#define VIRTIO_STATUS_FEATURES_OK 8U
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
#define USER_QUEUE_SIZE 8U
#define USER_QUEUE_USED_OFFSET 4096U
#define USER_QUEUE_COMMAND_OFFSET 8192U
#define USER_QUEUE_RESPONSE_OFFSET 12288U
#define USER_INPUT_DATA_OFFSET 8192U
#define USER_INPUT_QUEUE_SIZE 16U
#define USER_GPU_QUEUE_BYTES 16384U
#define USER_INPUT_QUEUE_BYTES 16384U
#define USER_GPU_MAX_WIDTH 800U
#define USER_GPU_MAX_HEIGHT 600U
#define USER_GPU_CHUNK_BYTES (1024U * 1024U)

#define VIRTIO_GPU_CMD_GET_DISPLAY_INFO 0x0100U
#define VIRTIO_GPU_CMD_RESOURCE_CREATE_2D 0x0101U
#define VIRTIO_GPU_CMD_SET_SCANOUT 0x0103U
#define VIRTIO_GPU_CMD_RESOURCE_FLUSH 0x0104U
#define VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D 0x0105U
#define VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING 0x0106U
#define VIRTIO_GPU_RESP_OK_NODATA 0x1100U
#define VIRTIO_GPU_RESP_OK_DISPLAY_INFO 0x1101U
#define VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM 2U

typedef struct {
    uint64_t address;
    uint32_t length;
    uint16_t flags;
    uint16_t next;
} VringDescriptor;

typedef struct {
    uint16_t flags;
    uint16_t index;
    uint16_t ring[USER_INPUT_QUEUE_SIZE];
    uint16_t used_event;
} VringAvailable;

typedef struct {
    uint32_t id;
    uint32_t length;
} VringUsedElement;

typedef struct {
    uint16_t flags;
    uint16_t index;
    VringUsedElement ring[USER_INPUT_QUEUE_SIZE];
    uint16_t available_event;
} VringUsed;

typedef struct {
    uint32_t type;
    uint32_t flags;
    uint64_t fence_id;
    uint32_t context_id;
    uint32_t padding;
} GpuHeader;

typedef struct {
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
} GpuRect;

typedef struct {
    GpuHeader header;
    struct {
        GpuRect rectangle;
        uint32_t enabled;
        uint32_t flags;
    } modes[16];
} GpuDisplayInfo;

typedef struct {
    uint32_t handle;
    uint32_t reset_generation;
    uint32_t version;
    uint32_t irq_handle;
    uint32_t irq_event;
    uint32_t irq_generation;
    uint64_t irq_count;
    uint32_t domain;
    volatile uint32_t* registers;
} UserDevice;

typedef struct {
    uint32_t handle;
    uint8_t* bytes;
    uint64_t address;
    uint64_t length;
} UserDma;

typedef struct {
    UserDevice device;
    UserDma queue;
    UserDma framebuffer[2];
    uint32_t framebuffer_count;
    uint32_t width;
    uint32_t height;
    uint32_t shared_handle;
    uint32_t* shared_pixels;
    uint16_t available;
    uint16_t used;
} UserGpu;

typedef struct {
    UserDevice device;
    UserDma queue;
    uint16_t used;
} UserInput;

static UserGpu g_gpu;
static UserInput g_inputs[2];
static uint32_t g_input_count;

static int device_fail(const char* stage) {
    neva_print("compositord: device setup failed: ");
    neva_println(stage);
    return -1;
}

static inline void barrier(void) {
    __asm__ volatile("dmb ish" ::: "memory");
}

static uint32_t read_reg(const UserDevice* device, uint32_t offset) {
    return device->registers[offset / sizeof(uint32_t)];
}

static void write_reg(const UserDevice* device, uint32_t offset,
                      uint32_t value) {
    device->registers[offset / sizeof(uint32_t)] = value;
}

static int open_class(uint32_t catalog, uint32_t device_class,
                      uint32_t ordinal, uint32_t maximum_buffers,
                      uint64_t maximum_bytes, UserDevice* output) {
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
        return device_fail("catalog-query");
    }
    listing.header.expected_generation = info.generation;
    if ((NevaStatus)(int64_t)sys_rpc(
            catalog, DEVICE_CATALOG_RPC_LIST,
            (uint64_t)(uintptr_t)&listing, sizeof(listing)) != NEVA_STATUS_OK) {
        return device_fail("catalog-list");
    }
    int selected = -1;
    uint32_t seen = 0;
    for (uint16_t index = 0; index < listing.header.entry_count; index++) {
        if (listing.entries[index].device_class != device_class) continue;
        if (seen++ == ordinal) {
            selected = index;
            break;
        }
    }
    if (selected < 0) {
        neva_print("compositord: device class absent: ");
        neva_print_int(device_class);
        neva_putc('\n');
        return 1;
    }
    NevaDeviceCatalogOpenV1 open = {
        .magic = NEVA_DEVICE_CATALOG_OPEN_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(open),
        .expected_device_id = listing.entries[selected].device_id,
        .expected_generation = info.generation,
        .entry_index = (uint16_t)selected,
        .requested_rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
            | HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_ADMIN,
    };
    int64_t handle = (int64_t)sys_rpc(
        catalog, DEVICE_CATALOG_RPC_OPEN,
        (uint64_t)(uintptr_t)&open, sizeof(open));
    if (handle <= 0 || handle > UINT32_MAX) return device_fail("device-open");
    output->handle = (uint32_t)handle;
    NevaDeviceInfoV1 device_info;
    if ((NevaStatus)(int64_t)sys_rpc(
            output->handle, DEVICE_RPC_QUERY,
            (uint64_t)(uintptr_t)&device_info, sizeof(device_info))
            != NEVA_STATUS_OK
        || device_info.device_class != device_class) {
        return device_fail("device-query");
    }
    output->reset_generation = device_info.reset_generation;
    NevaDeviceResourceOpenV1 resource = {
        .magic = NEVA_DEVICE_RESOURCE_OPEN_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(resource),
        .expected_reset_generation = device_info.reset_generation,
        .requested_rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
            | HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT,
    };
    resource.requested_rights |= HANDLE_RIGHT_ADMIN;
    int64_t irq = (int64_t)sys_rpc(
        output->handle, DEVICE_RPC_OPEN_IRQ,
        (uint64_t)(uintptr_t)&resource, sizeof(resource));
    NevaIrqInfoV1 irq_info;
    if (irq <= 0 || irq > UINT32_MAX
        || (NevaStatus)(int64_t)sys_rpc(
               (uint32_t)irq, IRQ_RPC_QUERY,
               (uint64_t)(uintptr_t)&irq_info, sizeof(irq_info))
               != NEVA_STATUS_OK) {
        return device_fail("irq-open-query");
    }
    output->irq_handle = (uint32_t)irq;
    int64_t event = sys_event_create(0, 1);
    if (event <= 0 || event > UINT32_MAX) return device_fail("irq-event");
    output->irq_event = (uint32_t)event;
    NevaIrqBindV1 bind = {
        .magic = NEVA_IRQ_BIND_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(bind),
        .event_handle = output->irq_event,
        .expected_generation = irq_info.generation,
        .flags = NEVA_IRQ_FLAG_MASK_ON_DELIVERY,
    };
    int64_t generation = (int64_t)sys_rpc(
        output->irq_handle, IRQ_RPC_BIND_EVENT,
        (uint64_t)(uintptr_t)&bind, sizeof(bind));
    if (generation <= 0 || generation > UINT32_MAX) {
        return device_fail("irq-bind");
    }
    output->irq_generation = (uint32_t)generation;

    resource.requested_rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
        | HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT;
    int64_t mmio = (int64_t)sys_rpc(
        output->handle, DEVICE_RPC_OPEN_MMIO,
        (uint64_t)(uintptr_t)&resource, sizeof(resource));
    NevaMmioMapV1 map = {
        .magic = NEVA_MMIO_MAP_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(map),
        .length = 0x200,
        .flags = NEVA_MMIO_FLAGS_MASK,
    };
    int64_t mapping = mmio > 0 ? (int64_t)sys_rpc(
        (uint32_t)mmio, MMIO_RPC_MAP,
        (uint64_t)(uintptr_t)&map, sizeof(map)) : -1;
    if (mapping <= 0) return device_fail("mmio-map");
    output->registers = (volatile uint32_t*)(uintptr_t)mapping;
    NevaDmaDomainCreateV1 create = {
        .magic = NEVA_DMA_DOMAIN_CREATE_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(create),
        .mode_ceiling = NEVA_DMA_BOUNCE,
        .maximum_buffers = maximum_buffers,
        .maximum_bytes = maximum_bytes,
    };
    int64_t domain = (int64_t)sys_rpc(
        output->handle, DEVICE_RPC_OPEN_DMA_DOMAIN,
        (uint64_t)(uintptr_t)&create, sizeof(create));
    if (domain <= 0 || domain > UINT32_MAX) return device_fail("dma-domain");
    output->domain = (uint32_t)domain;
    return 0;
}

static void service_irq(UserDevice* device) {
    if (!device->irq_handle
        || sys_event_wait(device->irq_event, 0, WAIT_NOHANG)
               != NEVA_STATUS_OK) {
        return;
    }
    uint32_t interrupt = read_reg(device, VIRTIO_MMIO_INTERRUPT_STATUS);
    if (interrupt) write_reg(device, VIRTIO_MMIO_INTERRUPT_ACK, interrupt);
    device->irq_count++;
    NevaIrqCompleteV1 complete = {
        .magic = NEVA_IRQ_COMPLETE_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(complete),
        .expected_generation = device->irq_generation,
        .observed_count = device->irq_count,
    };
    (void)sys_rpc(device->irq_handle, IRQ_RPC_COMPLETE,
                  (uint64_t)(uintptr_t)&complete, sizeof(complete));
}

static int allocate_dma(UserDevice* device, uint64_t bytes, UserDma* output) {
    NevaDmaAllocateV1 allocate = {
        .magic = NEVA_DMA_ALLOC_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(allocate),
        .byte_length = bytes,
        .alignment = 4096,
        .flags = NEVA_DMA_FLAGS_MASK,
    };
    int64_t handle = (int64_t)sys_rpc(
        device->domain, DMA_DOMAIN_RPC_ALLOCATE,
        (uint64_t)(uintptr_t)&allocate, sizeof(allocate));
    NevaDmaBufferInfoV1 info;
    if (handle <= 0 || handle > UINT32_MAX
        || (NevaStatus)(int64_t)sys_rpc(
               (uint32_t)handle, DMA_BUFFER_RPC_QUERY,
               (uint64_t)(uintptr_t)&info, sizeof(info)) != NEVA_STATUS_OK) {
        return -1;
    }
    int64_t mapping = (int64_t)sys_rpc(
        (uint32_t)handle, DMA_BUFFER_RPC_MAP_CPU, 0, 0);
    if (mapping <= 0) return -1;
    *output = (UserDma){
        .handle = (uint32_t)handle,
        .bytes = (uint8_t*)(uintptr_t)mapping,
        .address = info.device_address,
        .length = info.byte_length,
    };
    return 0;
}

static uint64_t offered_features(UserDevice* device) {
    write_reg(device, VIRTIO_MMIO_DEVICE_FEATURES_SEL, 0);
    uint64_t features = read_reg(device, VIRTIO_MMIO_DEVICE_FEATURES);
    if (device->version == 2) {
        write_reg(device, VIRTIO_MMIO_DEVICE_FEATURES_SEL, 1);
        features |= (uint64_t)read_reg(device, VIRTIO_MMIO_DEVICE_FEATURES) << 32;
    }
    return features;
}

static int begin_device(UserDevice* device, uint32_t virtio_id) {
    if (read_reg(device, VIRTIO_MMIO_MAGIC_VALUE) != VIRTIO_MAGIC
        || read_reg(device, VIRTIO_MMIO_DEVICE_ID) != virtio_id) return -1;
    device->version = read_reg(device, VIRTIO_MMIO_VERSION);
    if (device->version != 1 && device->version != 2) return -1;
    write_reg(device, VIRTIO_MMIO_STATUS, 0);
    barrier();
    uint32_t status = VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER;
    write_reg(device, VIRTIO_MMIO_STATUS, status);
    uint64_t offered = offered_features(device);
    if (device->version == 2 && (offered & VIRTIO_F_VERSION_1) == 0) return -1;
    uint64_t accepted = device->version == 2 ? VIRTIO_F_VERSION_1 : 0;
    write_reg(device, VIRTIO_MMIO_DRIVER_FEATURES_SEL, 0);
    write_reg(device, VIRTIO_MMIO_DRIVER_FEATURES, (uint32_t)accepted);
    if (device->version == 2) {
        write_reg(device, VIRTIO_MMIO_DRIVER_FEATURES_SEL, 1);
        write_reg(device, VIRTIO_MMIO_DRIVER_FEATURES,
                  (uint32_t)(accepted >> 32));
        status |= VIRTIO_STATUS_FEATURES_OK;
        write_reg(device, VIRTIO_MMIO_STATUS, status);
        if ((read_reg(device, VIRTIO_MMIO_STATUS)
             & VIRTIO_STATUS_FEATURES_OK) == 0) return -1;
    }
    return status;
}

static int setup_queue(UserDevice* device, UserDma* dma, uint32_t queue,
                       uint32_t queue_size) {
    write_reg(device, VIRTIO_MMIO_QUEUE_SEL, queue);
    if (read_reg(device, VIRTIO_MMIO_QUEUE_NUM_MAX) < queue_size) return -1;
    write_reg(device, VIRTIO_MMIO_QUEUE_NUM, queue_size);
    uint64_t descriptor = dma->address;
    uint64_t available = dma->address
        + (uint64_t)queue_size * sizeof(VringDescriptor);
    uint64_t used = dma->address + USER_QUEUE_USED_OFFSET;
    if (device->version == 1) {
        if ((descriptor >> 12) > UINT32_MAX) return -1;
        write_reg(device, VIRTIO_MMIO_GUEST_PAGE_SIZE, 4096);
        write_reg(device, VIRTIO_MMIO_QUEUE_ALIGN, 4096);
        write_reg(device, VIRTIO_MMIO_QUEUE_PFN,
                  (uint32_t)(descriptor >> 12));
    } else {
        write_reg(device, VIRTIO_MMIO_QUEUE_DESC_LOW, (uint32_t)descriptor);
        write_reg(device, VIRTIO_MMIO_QUEUE_DESC_HIGH,
                  (uint32_t)(descriptor >> 32));
        write_reg(device, VIRTIO_MMIO_QUEUE_AVAIL_LOW, (uint32_t)available);
        write_reg(device, VIRTIO_MMIO_QUEUE_AVAIL_HIGH,
                  (uint32_t)(available >> 32));
        write_reg(device, VIRTIO_MMIO_QUEUE_USED_LOW, (uint32_t)used);
        write_reg(device, VIRTIO_MMIO_QUEUE_USED_HIGH, (uint32_t)(used >> 32));
        write_reg(device, VIRTIO_MMIO_QUEUE_READY, 1);
    }
    return 0;
}

static int gpu_command(const void* command, uint32_t command_bytes,
                       void* response, uint32_t response_bytes) {
    VringDescriptor* descriptors = (VringDescriptor*)g_gpu.queue.bytes;
    VringAvailable* available = (VringAvailable*)(g_gpu.queue.bytes
        + USER_QUEUE_SIZE * sizeof(VringDescriptor));
    VringUsed* used = (VringUsed*)(g_gpu.queue.bytes + USER_QUEUE_USED_OFFSET);
    memcpy(g_gpu.queue.bytes + USER_QUEUE_COMMAND_OFFSET,
           command, command_bytes);
    memset(g_gpu.queue.bytes + USER_QUEUE_RESPONSE_OFFSET, 0, response_bytes);
    descriptors[0] = (VringDescriptor){
        .address = g_gpu.queue.address + USER_QUEUE_COMMAND_OFFSET,
        .length = command_bytes,
        .flags = VRING_DESC_F_NEXT,
        .next = 1,
    };
    descriptors[1] = (VringDescriptor){
        .address = g_gpu.queue.address + USER_QUEUE_RESPONSE_OFFSET,
        .length = response_bytes,
        .flags = VRING_DESC_F_WRITE,
    };
    available->ring[g_gpu.available % USER_QUEUE_SIZE] = 0;
    barrier();
    g_gpu.available++;
    available->index = g_gpu.available;
    barrier();
    write_reg(&g_gpu.device, VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    for (uint32_t spin = 0; spin < 10000000U; spin++) {
        barrier();
        if (used->index != g_gpu.used) {
            g_gpu.used = used->index;
            memcpy(response,
                   g_gpu.queue.bytes + USER_QUEUE_RESPONSE_OFFSET,
                   response_bytes);
            service_irq(&g_gpu.device);
            return 0;
        }
        if ((spin & 0xFFFFU) == 0) sys_yield();
    }
    return -1;
}

static int init_gpu(uint32_t catalog) {
    int opened = open_class(catalog, NEVA_DEVICE_DISPLAY, 0, 3,
                            3U * 1024U * 1024U, &g_gpu.device);
    if (opened != 0) return opened;
    int status = begin_device(&g_gpu.device, VIRTIO_DEVICE_GPU);
    if (status < 0) return device_fail("gpu-negotiate");
    if (allocate_dma(&g_gpu.device, USER_GPU_QUEUE_BYTES, &g_gpu.queue) < 0) {
        return device_fail("gpu-queue-dma");
    }
    if (setup_queue(&g_gpu.device, &g_gpu.queue, 0, USER_QUEUE_SIZE) < 0) {
        return device_fail("gpu-queue");
    }
    write_reg(&g_gpu.device, VIRTIO_MMIO_STATUS,
              (uint32_t)status | VIRTIO_STATUS_DRIVER_OK);
    GpuHeader query = { .type = VIRTIO_GPU_CMD_GET_DISPLAY_INFO };
    GpuDisplayInfo display;
    if (gpu_command(&query, sizeof(query), &display, sizeof(display)) < 0) {
        return device_fail("gpu-display-command");
    }
    if (display.header.type != VIRTIO_GPU_RESP_OK_DISPLAY_INFO
        || !display.modes[0].enabled) {
        return device_fail("gpu-display-response");
    }
    g_gpu.width = display.modes[0].rectangle.width;
    g_gpu.height = display.modes[0].rectangle.height;
    if (g_gpu.width > USER_GPU_MAX_WIDTH) g_gpu.width = USER_GPU_MAX_WIDTH;
    if (g_gpu.height > USER_GPU_MAX_HEIGHT) g_gpu.height = USER_GPU_MAX_HEIGHT;
    uint64_t framebuffer_bytes = (uint64_t)g_gpu.width * g_gpu.height * 4U;
    g_gpu.framebuffer_count = (uint32_t)(
        (framebuffer_bytes + USER_GPU_CHUNK_BYTES - 1U)
        / USER_GPU_CHUNK_BYTES);
    if (g_gpu.framebuffer_count == 0 || g_gpu.framebuffer_count > 2) {
        return device_fail("gpu-display-size");
    }
    for (uint32_t index = 0; index < g_gpu.framebuffer_count; index++) {
        uint64_t bytes = framebuffer_bytes - (uint64_t)index
            * USER_GPU_CHUNK_BYTES;
        if (bytes > USER_GPU_CHUNK_BYTES) bytes = USER_GPU_CHUNK_BYTES;
        if (allocate_dma(&g_gpu.device, bytes,
                         &g_gpu.framebuffer[index]) < 0) {
            return device_fail("gpu-framebuffer-dma");
        }
    }
    struct {
        GpuHeader header;
        uint32_t resource_id;
        uint32_t format;
        uint32_t width;
        uint32_t height;
    } create = {
        .header.type = VIRTIO_GPU_CMD_RESOURCE_CREATE_2D,
        .resource_id = 1,
        .format = VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM,
        .width = g_gpu.width,
        .height = g_gpu.height,
    };
    GpuHeader response;
    if (gpu_command(&create, sizeof(create), &response, sizeof(response)) < 0
        || response.type != VIRTIO_GPU_RESP_OK_NODATA) {
        return device_fail("gpu-create-resource");
    }
    struct {
        GpuHeader header;
        uint32_t resource_id;
        uint32_t entry_count;
        struct {
            uint64_t address;
            uint32_t length;
            uint32_t padding;
        } entries[2];
    } attach = {
        .header.type = VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING,
        .resource_id = 1,
        .entry_count = g_gpu.framebuffer_count,
    };
    for (uint32_t index = 0; index < g_gpu.framebuffer_count; index++) {
        attach.entries[index].address = g_gpu.framebuffer[index].address;
        attach.entries[index].length = (uint32_t)g_gpu.framebuffer[index].length;
    }
    uint32_t attach_bytes = sizeof(GpuHeader) + 8U
        + g_gpu.framebuffer_count * 16U;
    if (gpu_command(&attach, attach_bytes, &response, sizeof(response)) < 0
        || response.type != VIRTIO_GPU_RESP_OK_NODATA) {
        return device_fail("gpu-attach-backing");
    }
    struct {
        GpuHeader header;
        GpuRect rectangle;
        uint32_t scanout;
        uint32_t resource_id;
    } scanout = {
        .header.type = VIRTIO_GPU_CMD_SET_SCANOUT,
        .rectangle = { 0, 0, g_gpu.width, g_gpu.height },
        .resource_id = 1,
    };
    if (gpu_command(&scanout, sizeof(scanout), &response, sizeof(response)) < 0
        || response.type != VIRTIO_GPU_RESP_OK_NODATA) {
        return device_fail("gpu-set-scanout");
    }
    g_gpu.shared_handle = sys_shm_create((size_t)framebuffer_bytes);
    g_gpu.shared_pixels = (uint32_t*)sys_shm_map(g_gpu.shared_handle);
    return g_gpu.shared_handle && g_gpu.shared_pixels
            && g_gpu.shared_pixels != (void*)-1
        ? 0 : device_fail("gpu-shared-framebuffer");
}

static int init_input(uint32_t catalog, uint32_t ordinal) {
    UserInput* input = &g_inputs[ordinal];
    int opened = open_class(catalog, NEVA_DEVICE_INPUT, ordinal, 1,
                            USER_INPUT_QUEUE_BYTES, &input->device);
    if (opened != 0) return opened;
    int status = begin_device(&input->device, VIRTIO_DEVICE_INPUT);
    if (status < 0) return device_fail("input-negotiate");
    if (allocate_dma(&input->device, USER_INPUT_QUEUE_BYTES,
                     &input->queue) < 0) {
        return device_fail("input-dma");
    }
    if (setup_queue(&input->device, &input->queue, 0,
                    USER_INPUT_QUEUE_SIZE) < 0) {
        return device_fail("input-queue");
    }
    VringDescriptor* descriptors = (VringDescriptor*)input->queue.bytes;
    VringAvailable* available = (VringAvailable*)(input->queue.bytes
        + USER_INPUT_QUEUE_SIZE * sizeof(VringDescriptor));
    for (uint32_t index = 0; index < USER_INPUT_QUEUE_SIZE; index++) {
        descriptors[index] = (VringDescriptor){
            .address = input->queue.address + USER_INPUT_DATA_OFFSET
                + index * sizeof(NevaInputEvent),
            .length = sizeof(NevaInputEvent),
            .flags = VRING_DESC_F_WRITE,
        };
        available->ring[index] = (uint16_t)index;
    }
    available->index = USER_INPUT_QUEUE_SIZE;
    barrier();
    write_reg(&input->device, VIRTIO_MMIO_STATUS,
              (uint32_t)status | VIRTIO_STATUS_DRIVER_OK);
    write_reg(&input->device, VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    return 0;
}

int compositor_devices_init(uint32_t catalog, uint32_t* width,
                            uint32_t* height, uint32_t* framebuffer_handle,
                            uint32_t** pixels) {
    if (!catalog || !width || !height || !framebuffer_handle || !pixels) {
        return -1;
    }
    int gpu = init_gpu(catalog);
    if (gpu != 0) return gpu;
    for (uint32_t ordinal = 0; ordinal < 2; ordinal++) {
        int input = init_input(catalog, ordinal);
        if (input < 0) return -1;
        if (input > 0) break;
        g_input_count++;
    }
    if (g_input_count == 0) return -1;
    *width = g_gpu.width;
    *height = g_gpu.height;
    *framebuffer_handle = g_gpu.shared_handle;
    *pixels = g_gpu.shared_pixels;
    neva_println("B7_EL0_GPU_INPUT: delegated resources PASS");
    return 0;
}

uint32_t compositor_devices_read_input(NevaInputEvent* events,
                                       uint32_t maximum) {
    uint32_t count = 0;
    for (uint32_t device_index = 0; device_index < g_input_count; device_index++) {
        UserInput* input = &g_inputs[device_index];
        VringUsed* used = (VringUsed*)(
            input->queue.bytes + USER_QUEUE_USED_OFFSET);
        VringAvailable* available = (VringAvailable*)(
            input->queue.bytes
                + USER_INPUT_QUEUE_SIZE * sizeof(VringDescriptor));
        while (input->used != used->index && count < maximum) {
            VringUsedElement element =
                used->ring[input->used % USER_INPUT_QUEUE_SIZE];
            if (element.id < USER_INPUT_QUEUE_SIZE
                && element.length == sizeof(NevaInputEvent)) {
                events[count++] = *(NevaInputEvent*)(input->queue.bytes
                    + USER_INPUT_DATA_OFFSET
                    + element.id * sizeof(NevaInputEvent));
                available->ring[available->index % USER_INPUT_QUEUE_SIZE]
                    = (uint16_t)element.id;
                barrier();
                available->index++;
            }
            input->used++;
        }
        write_reg(&input->device, VIRTIO_MMIO_QUEUE_NOTIFY, 0);
        service_irq(&input->device);
    }
    return count;
}

static void copy_to_gpu(uint64_t offset, const uint8_t* source,
                        uint64_t length) {
    while (length != 0) {
        uint32_t chunk = (uint32_t)(offset / USER_GPU_CHUNK_BYTES);
        uint64_t within = offset % USER_GPU_CHUNK_BYTES;
        uint64_t bytes = g_gpu.framebuffer[chunk].length - within;
        if (bytes > length) bytes = length;
        memcpy(g_gpu.framebuffer[chunk].bytes + within, source, (size_t)bytes);
        offset += bytes;
        source += bytes;
        length -= bytes;
    }
}

int compositor_devices_flush(uint32_t x, uint32_t y,
                             uint32_t width, uint32_t height) {
    if (!g_gpu.shared_pixels || x >= g_gpu.width || y >= g_gpu.height
        || width == 0 || height == 0 || width > g_gpu.width - x
        || height > g_gpu.height - y) return -1;
    for (uint32_t row = 0; row < height; row++) {
        uint64_t offset = ((uint64_t)(y + row) * g_gpu.width + x) * 4U;
        copy_to_gpu(offset, (const uint8_t*)g_gpu.shared_pixels + offset,
                    (uint64_t)width * 4U);
    }
    struct {
        GpuHeader header;
        GpuRect rectangle;
        uint64_t offset;
        uint32_t resource_id;
        uint32_t padding;
    } transfer = {
        .header.type = VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D,
        .rectangle = { x, y, width, height },
        .offset = ((uint64_t)y * g_gpu.width + x) * 4U,
        .resource_id = 1,
    };
    GpuHeader response;
    if (gpu_command(&transfer, sizeof(transfer), &response, sizeof(response)) < 0
        || response.type != VIRTIO_GPU_RESP_OK_NODATA) return -1;
    struct {
        GpuHeader header;
        GpuRect rectangle;
        uint32_t resource_id;
        uint32_t padding;
    } flush = {
        .header.type = VIRTIO_GPU_CMD_RESOURCE_FLUSH,
        .rectangle = { x, y, width, height },
        .resource_id = 1,
    };
    return gpu_command(&flush, sizeof(flush), &response, sizeof(response)) == 0
            && response.type == VIRTIO_GPU_RESP_OK_NODATA ? 0 : -1;
}
