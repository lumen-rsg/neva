#include "libneva.h"

#include "device_abi.h"
#include "input_service.h"
#include "logical_device.h"
#include "service.h"

#include <stddef.h>
#include <stdint.h>

#define INITD_CONTROL_READY 1U

#define VIRTIO_MAGIC 0x74726976U
#define VIRTIO_DEVICE_INPUT 18U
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
#define VIRTIO_MMIO_CONFIG 0x100U

#define VRING_DESC_F_WRITE 2U

#define VINPUT_QUEUE_SIZE 64U
#define VINPUT_DMA_BYTES 65536U
#define VINPUT_DESC_OFFSET 0U
#define VINPUT_AVAIL_OFFSET 1024U
#define VINPUT_USED_OFFSET 4096U
#define VINPUT_EVENTS_OFFSET 8192U

#define VINPUT_CFG_SELECT_ID_NAME 0x01U
#define VINPUT_CFG_SELECT_EV_BITS 0x11U

#define EV_SYN 0x00U
#define EV_KEY 0x01U
#define EV_REL 0x02U
#define EV_ABS 0x03U

#define VINPUT_RING_CAP 128U

typedef struct {
    uint64_t address;
    uint32_t length;
    uint16_t flags;
    uint16_t next;
} VringDescriptor;

typedef struct {
    uint16_t flags;
    uint16_t index;
    uint16_t ring[VINPUT_QUEUE_SIZE];
    uint16_t used_event;
} VringAvailable;

typedef struct {
    uint32_t id;
    uint32_t length;
} VringUsedElement;

typedef struct {
    uint16_t flags;
    uint16_t index;
    VringUsedElement ring[VINPUT_QUEUE_SIZE];
    uint16_t available_event;
} VringUsed;

typedef struct {
    uint16_t type;
    uint16_t code;
    uint32_t value;
} VirtioInputWireEvent;

typedef struct {
    volatile uint32_t* registers;
    uint8_t* dma;
    uint64_t dma_address;
    uint32_t dma_handle;
    uint32_t dma_sync_generation;
    uint32_t device_handle;
    uint32_t system_handle;
    uint32_t irq_handle;
    uint32_t irq_event;
    uint32_t irq_generation;
    uint64_t irq_count;
    uint32_t wake_event;
    uint32_t irq_pending;
    int irq_thread_started;
    uint32_t reset_generation;
    uint32_t version;
    uint16_t used_idx;

    uint32_t ready_event;
    uint64_t capabilities;
    uint64_t event_count;
    char device_name[32];

    NevaInputEventV1 ring[VINPUT_RING_CAP];
    uint32_t ring_head;
    uint32_t ring_tail;
} VirtioInputDevice;

static VirtioInputDevice g_input;
static uint8_t g_irq_stack[8192] __attribute__((aligned(16)));

static uint32_t startup_handle(const char* name, uint32_t type) {
    NevaStartupHandleV1 record;
    if (neva_startup_find(name, &record) != NEVA_STATUS_OK
        || (type != 0 && record.object_type != type)) {
        return NEVA_INVALID_HANDLE;
    }
    return record.handle;
}

static int fail_stage(const char* stage) {
    neva_log_kv(NEVA_LOG_ERR, "DRV_VIRTIO_INPUT: stage=", stage);
    return -1;
}

static uint32_t reg_read(const VirtioInputDevice* dev, uint32_t offset) {
    return dev->registers[offset / sizeof(uint32_t)];
}

static void reg_write(VirtioInputDevice* dev, uint32_t offset, uint32_t value) {
    dev->registers[offset / sizeof(uint32_t)] = value;
}

static uint8_t query_config_select(VirtioInputDevice* dev, uint8_t select,
                                   uint8_t subsel) {
    reg_write(dev, VIRTIO_MMIO_CONFIG,
              (uint32_t)select | ((uint32_t)subsel << 8));
    neva_memory_barrier();
    return (uint8_t)((reg_read(dev, VIRTIO_MMIO_CONFIG) >> 16) & 0xFFU);
}

static void read_device_name(VirtioInputDevice* dev) {
    memset(dev->device_name, 0, sizeof(dev->device_name));
    uint8_t name_len = query_config_select(dev, VINPUT_CFG_SELECT_ID_NAME, 0U);
    if (name_len > 0) {
        uint32_t words[4];
        words[0] = reg_read(dev, VIRTIO_MMIO_CONFIG + 8U);
        words[1] = reg_read(dev, VIRTIO_MMIO_CONFIG + 12U);
        words[2] = reg_read(dev, VIRTIO_MMIO_CONFIG + 16U);
        words[3] = reg_read(dev, VIRTIO_MMIO_CONFIG + 20U);
        uint8_t copy_len = name_len < 16U ? name_len : 16U;
        memcpy(dev->device_name, words, copy_len);
    }
    if (dev->device_name[0] == '\0') {
        memcpy(dev->device_name, "virtio-input", 13U);
    }
}

static int open_device_resources(VirtioInputDevice* dev) {
    dev->device_handle = startup_handle("device", NEVA_OBJECT_TYPE_DEVICE);
    dev->system_handle = startup_handle("system", 0);
    if (!dev->device_handle) return fail_stage("device-handle");

    NevaDeviceInfoV1 device_info;
    if ((NevaStatus)(int64_t)sys_rpc(
            dev->device_handle, DEVICE_RPC_QUERY,
            (uint64_t)(uintptr_t)&device_info, sizeof(device_info))
            != NEVA_STATUS_OK
        || device_info.device_class != NEVA_DEVICE_INPUT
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
        .maximum_bytes = VINPUT_DMA_BYTES,
    };
    int64_t domain = (int64_t)sys_rpc(
        dev->device_handle, DEVICE_RPC_OPEN_DMA_DOMAIN,
        (uint64_t)(uintptr_t)&create, sizeof(create));
    NevaDmaAllocateV1 allocate = {
        .magic = NEVA_DMA_ALLOC_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(allocate),
        .byte_length = VINPUT_DMA_BYTES,
        .alignment = 4096U,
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

    int64_t ready_ev = sys_event_create(0, 1);
    if (ready_ev <= 0 || ready_ev > UINT32_MAX) return fail_stage("ready-ev");
    dev->ready_event = (uint32_t)ready_ev;
    int64_t wake_ev = sys_event_create(0, 1);
    if (wake_ev <= 0 || wake_ev > UINT32_MAX) return fail_stage("wake-ev");
    dev->wake_event = (uint32_t)wake_ev;
    return 0;
}

static void input_dma_sync(VirtioInputDevice* dev, uint32_t method,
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

static int setup_device(VirtioInputDevice* dev) {
    if (reg_read(dev, VIRTIO_MMIO_MAGIC_VALUE) != VIRTIO_MAGIC
        || reg_read(dev, VIRTIO_MMIO_DEVICE_ID) != VIRTIO_DEVICE_INPUT) {
        return fail_stage("magic");
    }
    dev->version = reg_read(dev, VIRTIO_MMIO_VERSION);
    if (dev->version != 1U && dev->version != 2U) return fail_stage("version");

    reg_write(dev, VIRTIO_MMIO_STATUS, 0U);
    reg_write(dev, VIRTIO_MMIO_STATUS,
              VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER);

    uint64_t accepted = 0ULL;
    if (dev->version == 2U) {
        reg_write(dev, VIRTIO_MMIO_DEVICE_FEATURES_SEL, 1U);
        if ((reg_read(dev, VIRTIO_MMIO_DEVICE_FEATURES) & 1U) != 0) {
            accepted |= VIRTIO_F_VERSION_1;
        }
    }
    reg_write(dev, VIRTIO_MMIO_DRIVER_FEATURES_SEL, 0U);
    reg_write(dev, VIRTIO_MMIO_DRIVER_FEATURES, 0U);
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

    read_device_name(dev);

    dev->capabilities = 0ULL;
    if (query_config_select(dev, VINPUT_CFG_SELECT_EV_BITS, EV_KEY) > 0) {
        dev->capabilities |= NEVA_INPUT_CAP_KEY;
    }
    if (query_config_select(dev, VINPUT_CFG_SELECT_EV_BITS, EV_REL) > 0) {
        dev->capabilities |= NEVA_INPUT_CAP_POINTER_REL | NEVA_INPUT_CAP_WHEEL;
    }
    if (query_config_select(dev, VINPUT_CFG_SELECT_EV_BITS, EV_ABS) > 0) {
        dev->capabilities |= NEVA_INPUT_CAP_POINTER_ABS;
    }
    if (dev->capabilities == 0ULL) dev->capabilities = NEVA_INPUT_CAP_KEY;

    reg_write(dev, VIRTIO_MMIO_QUEUE_SEL, 0U);
    if (reg_read(dev, VIRTIO_MMIO_QUEUE_NUM_MAX) < VINPUT_QUEUE_SIZE) {
        return fail_stage("queue-max");
    }
    reg_write(dev, VIRTIO_MMIO_QUEUE_NUM, VINPUT_QUEUE_SIZE);
    uint64_t desc_addr = dev->dma_address + VINPUT_DESC_OFFSET;
    uint64_t avail_addr = dev->dma_address + VINPUT_AVAIL_OFFSET;
    uint64_t used_addr = dev->dma_address + VINPUT_USED_OFFSET;
    if (dev->version == 1U) {
        reg_write(dev, VIRTIO_MMIO_GUEST_PAGE_SIZE, 4096U);
        reg_write(dev, VIRTIO_MMIO_QUEUE_ALIGN, 4096U);
        reg_write(dev, VIRTIO_MMIO_QUEUE_PFN,
                  (uint32_t)(dev->dma_address >> 12));
    } else {
        reg_write(dev, VIRTIO_MMIO_QUEUE_DESC_LOW, (uint32_t)desc_addr);
        reg_write(dev, VIRTIO_MMIO_QUEUE_DESC_HIGH, (uint32_t)(desc_addr >> 32));
        reg_write(dev, VIRTIO_MMIO_QUEUE_AVAIL_LOW, (uint32_t)avail_addr);
        reg_write(dev, VIRTIO_MMIO_QUEUE_AVAIL_HIGH, (uint32_t)(avail_addr >> 32));
        reg_write(dev, VIRTIO_MMIO_QUEUE_USED_LOW, (uint32_t)used_addr);
        reg_write(dev, VIRTIO_MMIO_QUEUE_USED_HIGH, (uint32_t)(used_addr >> 32));
        reg_write(dev, VIRTIO_MMIO_QUEUE_READY, 1U);
    }

    VringDescriptor* desc = (VringDescriptor*)(dev->dma + VINPUT_DESC_OFFSET);
    VringAvailable* avail = (VringAvailable*)(dev->dma + VINPUT_AVAIL_OFFSET);
    for (uint16_t i = 0; i < VINPUT_QUEUE_SIZE; i++) {
        desc[i] = (VringDescriptor){
            .address = dev->dma_address + VINPUT_EVENTS_OFFSET
                + (uint64_t)i * sizeof(VirtioInputWireEvent),
            .length = sizeof(VirtioInputWireEvent),
            .flags = VRING_DESC_F_WRITE,
            .next = 0,
        };
        avail->ring[i] = i;
    }
    neva_memory_barrier();
    avail->index = VINPUT_QUEUE_SIZE;
    neva_memory_barrier();
    input_dma_sync(dev, DMA_BUFFER_RPC_SYNC_FOR_DEVICE, VINPUT_DESC_OFFSET,
                   VINPUT_USED_OFFSET - VINPUT_DESC_OFFSET);

    reg_write(dev, VIRTIO_MMIO_STATUS,
              VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER
                  | VIRTIO_STATUS_FEATURES_OK | VIRTIO_STATUS_DRIVER_OK);
    reg_write(dev, VIRTIO_MMIO_QUEUE_NOTIFY, 0U);
    return 0;
}

static void virtio_input_irq_thread(uint64_t arg) {
    VirtioInputDevice* dev = (VirtioInputDevice*)(uintptr_t)arg;
    while (1) {
        if (sys_event_wait(dev->irq_event, NEVA_DEADLINE_INFINITE, 0)
            == NEVA_STATUS_OK) {
            __atomic_store_n(&dev->irq_pending, 1U, __ATOMIC_RELEASE);
            if (dev->wake_event) (void)sys_event_signal(dev->wake_event, 1);
        }
    }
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

static void drain_input_events(VirtioInputDevice* dev) {
    int ack_irq = 0;
    if (dev->irq_thread_started) {
        ack_irq = __atomic_load_n(&dev->irq_pending, __ATOMIC_ACQUIRE) != 0U;
        if (ack_irq) __atomic_store_n(&dev->irq_pending, 0U, __ATOMIC_RELEASE);
    } else if (dev->irq_handle
               && sys_event_wait(dev->irq_event, 0, EVENT_WAIT_NONBLOCK)
                      == NEVA_STATUS_OK) {
        ack_irq = 1;
    }
    if (dev->irq_handle && ack_irq) {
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

    VringUsed* used = (VringUsed*)(dev->dma + VINPUT_USED_OFFSET);
    VringAvailable* avail = (VringAvailable*)(dev->dma + VINPUT_AVAIL_OFFSET);
    input_dma_sync(dev, DMA_BUFFER_RPC_SYNC_FOR_CPU, VINPUT_USED_OFFSET,
                   sizeof(VringUsed));
    neva_memory_barrier();

    if (dev->used_idx == used->index) return;

    uint32_t added = 0;
    uint32_t reposted = 0;
    uint64_t now_ms = dev->system_handle
        ? sys_rpc(dev->system_handle, SYSTEM_RPC_UPTIME, 0, 0) : 0;

    while (dev->used_idx != used->index) {
        VringUsedElement elem = used->ring[dev->used_idx % VINPUT_QUEUE_SIZE];
        dev->used_idx++;
        if (elem.id < VINPUT_QUEUE_SIZE) {
            uint32_t evt_off = VINPUT_EVENTS_OFFSET
                + elem.id * sizeof(VirtioInputWireEvent);
            input_dma_sync(dev, DMA_BUFFER_RPC_SYNC_FOR_CPU, evt_off,
                           sizeof(VirtioInputWireEvent));
            const VirtioInputWireEvent* wire =
                (const VirtioInputWireEvent*)(dev->dma + evt_off);
            uint32_t next_head = (dev->ring_head + 1U) % VINPUT_RING_CAP;
            if (next_head != dev->ring_tail) {
                dev->ring[dev->ring_head] = (NevaInputEventV1){
                    .timestamp_ms = now_ms,
                    .type = wire->type,
                    .code = wire->code,
                    .value = (int32_t)wire->value,
                };
                dev->ring_head = next_head;
                dev->event_count++;
                added++;
            }
            avail->ring[avail->index % VINPUT_QUEUE_SIZE] = (uint16_t)elem.id;
            neva_memory_barrier();
            avail->index++;
            reposted = 1;
        }
    }
    if (reposted) {
        input_dma_sync(dev, DMA_BUFFER_RPC_SYNC_FOR_DEVICE, VINPUT_AVAIL_OFFSET,
                       sizeof(VringAvailable));
        neva_memory_barrier();
        reg_write(dev, VIRTIO_MMIO_QUEUE_NOTIFY, 0U);
    }
    if (added > 0 && dev->ready_event) {
        (void)sys_event_signal(dev->ready_event, 1);
    }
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

static NevaStatus serve_call(VirtioInputDevice* dev,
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
            .name = "input0",
            .logical_id = 1ULL,
            .interface_id = NEVA_INPUT_DRIVER_INTERFACE_ID,
            .capabilities = dev->capabilities,
            .device_class = NEVA_DEVICE_INPUT,
            .state = NEVA_LDEV_STATE_ONLINE,
            .generation = 1U,
        };
        memcpy((void*)(uintptr_t)call->arg0, &info, sizeof(info));
        return NEVA_STATUS_OK;
    }
    if (call->method == INPUT_DRIVER_RPC_QUERY) {
        if (call->payload_length != sizeof(NevaInputInfoV1)) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaInputInfoV1 info = {
            .magic = NEVA_INPUT_INFO_MAGIC,
            .version = NEVA_INPUT_SERVICE_ABI_VERSION,
            .size = sizeof(info),
            .capabilities = dev->capabilities,
            .generation = 1U,
            .flags = 0,
            .event_count = dev->event_count,
        };
        memcpy(info.device_name, dev->device_name, sizeof(info.device_name));
        memcpy((void*)(uintptr_t)call->arg0, &info, sizeof(info));
        return NEVA_STATUS_OK;
    }
    if (call->method == INPUT_DRIVER_RPC_DUP_EVENT) {
        if (call->payload_length != 0) return NEVA_STATUS_INVALID_ARGUMENT;
        uint32_t dup = sys_handle_dup(
            dev->ready_event,
            HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC | HANDLE_RIGHT_TRANSFER);
        if (!dup) return NEVA_STATUS_BAD_HANDLE;
        *out_handle = dup;
        return NEVA_STATUS_OK;
    }
    if (call->method == INPUT_DRIVER_RPC_READ_EVENTS) {
        if (call->payload_length != sizeof(NevaInputBatchV1)) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        drain_input_events(dev);
        NevaInputBatchV1 batch = {
            .magic = NEVA_INPUT_BATCH_MAGIC,
            .version = NEVA_INPUT_SERVICE_ABI_VERSION,
            .size = sizeof(batch),
        };
        while (batch.count < NEVA_INPUT_BATCH_MAX
               && dev->ring_tail != dev->ring_head) {
            batch.events[batch.count++] = dev->ring[dev->ring_tail];
            dev->ring_tail = (dev->ring_tail + 1U) % VINPUT_RING_CAP;
        }
        batch.has_more = (dev->ring_tail != dev->ring_head) ? 1U : 0U;
        memcpy((void*)(uintptr_t)call->arg0, &batch, sizeof(batch));
        return NEVA_STATUS_OK;
    }
    return NEVA_STATUS_NOT_SUPPORTED;
}

void main(void) {
    if (open_device_resources(&g_input) < 0 || setup_device(&g_input) < 0) {
        sys_exit(1);
    }
    NevaThreadCreateV1 irq_req = {
        .magic = NEVA_THREAD_CREATE_MAGIC,
        .version = NEVA_THREAD_CREATE_VERSION,
        .size = sizeof(irq_req),
        .entry = (uint64_t)(uintptr_t)virtio_input_irq_thread,
        .stack = (uint64_t)(uintptr_t)(g_irq_stack + sizeof(g_irq_stack)),
        .arg = (uint64_t)(uintptr_t)&g_input,
    };
    if (sys_thread_create(&irq_req) > 0) {
        g_input.irq_thread_started = 1;
    }
    uint32_t binding = bind_port_with_event(g_input.wake_event);
    if (!binding) binding = neva_activation_bind();
    if (!binding || !notify_ready()) sys_exit(1);
    neva_log_ok("DRV_VIRTIO_INPUT: ready");

    while (1) {
        drain_input_events(&g_input);
        uint64_t deadline = NEVA_DEADLINE_INFINITE;
        if (!g_input.irq_thread_started) {
            uint64_t now = g_input.system_handle
                ? sys_rpc(g_input.system_handle, SYSTEM_RPC_UPTIME, 0, 0) : 0;
            deadline = (now + 16U) * 1000000ULL;
        }
        NevaServiceInvocation call = sys_service_recv_or_wake(binding, deadline);
        if (call.status == NEVA_STATUS_WOULD_BLOCK
            || call.status == NEVA_STATUS_TIMED_OUT
            || call.status == NEVA_STATUS_CANCELLED) {
            continue;
        }
        if (call.status != NEVA_STATUS_OK) sys_exit(1);
        uint32_t reply_handle = NEVA_INVALID_HANDLE;
        NevaStatus status = serve_call(&g_input, &call, &reply_handle);
        if (sys_service_reply(binding, call.invocation,
                              (uint64_t)(int64_t)status, reply_handle)
            != NEVA_STATUS_OK) {
            if (reply_handle) (void)sys_handle_close(reply_handle);
            sys_exit(1);
        }
    }
}
