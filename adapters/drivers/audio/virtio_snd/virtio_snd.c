#include "libneva.h"

#include "audio_service.h"
#include "device_abi.h"
#include "logical_device.h"
#include "service.h"

#include <stddef.h>
#include <stdint.h>

#ifndef NEVA_DMA_FLAG_COHERENT
#define NEVA_DMA_FLAG_COHERENT (1U << 4)
#endif

#define INITD_CONTROL_READY 1U

#define VIRTIO_MAGIC              0x74726976U
#define VIRTIO_DEVICE_SOUND       25U
#define VIRTIO_STATUS_ACKNOWLEDGE 1U
#define VIRTIO_STATUS_DRIVER      2U
#define VIRTIO_STATUS_DRIVER_OK   4U
#define VIRTIO_STATUS_FEATURES_OK 8U
#define VIRTIO_STATUS_FAILED      128U
#define VIRTIO_F_VERSION_1        (1ULL << 32)
#define VIRTIO_SND_F_CTLS         (1ULL << 0)

#define VIRTIO_PCI_CAP_COMMON_CFG 1U
#define VIRTIO_PCI_CAP_NOTIFY_CFG 2U
#define VIRTIO_PCI_CAP_ISR_CFG    3U
#define VIRTIO_PCI_CAP_DEVICE_CFG 4U

#define VIRTIO_MMIO_MAGIC_VALUE         0x000U
#define VIRTIO_MMIO_VERSION             0x004U
#define VIRTIO_MMIO_DEVICE_ID           0x008U
#define VIRTIO_MMIO_DEVICE_FEATURES     0x010U
#define VIRTIO_MMIO_DEVICE_FEATURES_SEL 0x014U
#define VIRTIO_MMIO_DRIVER_FEATURES     0x020U
#define VIRTIO_MMIO_DRIVER_FEATURES_SEL 0x024U
#define VIRTIO_MMIO_GUEST_PAGE_SIZE     0x028U
#define VIRTIO_MMIO_QUEUE_SEL           0x030U
#define VIRTIO_MMIO_QUEUE_NUM_MAX       0x034U
#define VIRTIO_MMIO_QUEUE_NUM           0x038U
#define VIRTIO_MMIO_QUEUE_ALIGN         0x03CU
#define VIRTIO_MMIO_QUEUE_PFN           0x040U
#define VIRTIO_MMIO_QUEUE_READY         0x044U
#define VIRTIO_MMIO_QUEUE_NOTIFY        0x050U
#define VIRTIO_MMIO_INTERRUPT_STATUS    0x060U
#define VIRTIO_MMIO_INTERRUPT_ACK       0x064U
#define VIRTIO_MMIO_STATUS              0x070U
#define VIRTIO_MMIO_QUEUE_DESC_LOW      0x080U
#define VIRTIO_MMIO_QUEUE_DESC_HIGH     0x084U
#define VIRTIO_MMIO_QUEUE_AVAIL_LOW     0x090U
#define VIRTIO_MMIO_QUEUE_AVAIL_HIGH    0x094U
#define VIRTIO_MMIO_QUEUE_USED_LOW      0x0A0U
#define VIRTIO_MMIO_QUEUE_USED_HIGH     0x0A4U
#define VIRTIO_MMIO_CONFIG              0x100U

#define VIRTIO_SND_VQ_CONTROL 0U
#define VIRTIO_SND_VQ_EVENT   1U
#define VIRTIO_SND_VQ_TX      2U
#define VIRTIO_SND_VQ_RX      3U
#define VIRTIO_SND_VQ_MAX     4U

#define VIRTIO_SND_D_OUTPUT 0U
#define VIRTIO_SND_D_INPUT  1U

#define VIRTIO_SND_R_PCM_INFO       0x0100U
#define VIRTIO_SND_R_PCM_SET_PARAMS 0x0101U
#define VIRTIO_SND_R_PCM_PREPARE    0x0102U
#define VIRTIO_SND_R_PCM_RELEASE    0x0103U
#define VIRTIO_SND_R_PCM_START      0x0104U
#define VIRTIO_SND_R_PCM_STOP       0x0105U

#define VIRTIO_SND_EVT_PCM_PERIOD_ELAPSED 0x1100U
#define VIRTIO_SND_EVT_PCM_XRUN           0x1101U

#define VIRTIO_SND_S_OK       0x8000U
#define VIRTIO_SND_S_BAD_MSG  0x8001U
#define VIRTIO_SND_S_NOT_SUPP 0x8002U
#define VIRTIO_SND_S_IO_ERR   0x8003U

#define VIRTIO_SND_PCM_FMT_MU_LAW 1U
#define VIRTIO_SND_PCM_FMT_A_LAW  2U
#define VIRTIO_SND_PCM_FMT_S8     3U
#define VIRTIO_SND_PCM_FMT_U8     4U
#define VIRTIO_SND_PCM_FMT_S16    5U
#define VIRTIO_SND_PCM_FMT_S32    17U
#define VIRTIO_SND_PCM_FMT_FLOAT  19U

#define VIRTIO_SND_PCM_RATE_8000  1U
#define VIRTIO_SND_PCM_RATE_11025 2U
#define VIRTIO_SND_PCM_RATE_16000 3U
#define VIRTIO_SND_PCM_RATE_22050 4U
#define VIRTIO_SND_PCM_RATE_32000 5U
#define VIRTIO_SND_PCM_RATE_44100 6U
#define VIRTIO_SND_PCM_RATE_48000 7U
#define VIRTIO_SND_PCM_RATE_64000 8U
#define VIRTIO_SND_PCM_RATE_88200 9U
#define VIRTIO_SND_PCM_RATE_96000 10U

#define VRING_DESC_F_NEXT  1U
#define VRING_DESC_F_WRITE 2U

#define VSND_CTRL_QUEUE_SIZE  16U
#define VSND_EVENT_QUEUE_SIZE 16U
#define VSND_IO_QUEUE_SIZE    32U
#define VSND_IO_SLOTS         8U
#define VSND_IO_SLOT_STRIDE   16384U
#define VSND_IO_MAX_PERIOD    8192U
#define VSND_IO_MIN_PERIOD    512U

#define VSND_CTRL_DMA_BYTES  65536U
#define VSND_EVENT_DMA_BYTES 65536U
#define VSND_IO_DMA_BYTES    262144U

#define VSND_CTRL_DESC_OFF  0U
#define VSND_CTRL_AVAIL_OFF 256U
#define VSND_CTRL_USED_OFF  4096U
#define VSND_CTRL_CMD_OFF   8192U
#define VSND_CTRL_RESP_OFF  16384U

#define VSND_EVENT_DESC_OFF  0U
#define VSND_EVENT_AVAIL_OFF 256U
#define VSND_EVENT_USED_OFF  4096U
#define VSND_EVENT_BUF_OFF   8192U

#define VSND_IO_DESC_OFF  0U
#define VSND_IO_AVAIL_OFF 512U
#define VSND_IO_USED_OFF  4096U
#define VSND_IO_DATA_OFF  8192U

#define VSND_MAX_STREAMS 16U

typedef enum {
    VSND_STREAM_IDLE = 0,
    VSND_STREAM_PARAMS_SET = 1,
    VSND_STREAM_PREPARED = 2,
    VSND_STREAM_RUNNING = 3,
} VsndStreamState;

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
    uint16_t ring[VSND_CTRL_QUEUE_SIZE];
    uint16_t used_event;
} VringCtrlAvail;

typedef struct {
    uint32_t id;
    uint32_t length;
} VringUsedElement;

typedef struct {
    uint16_t flags;
    uint16_t index;
    VringUsedElement ring[VSND_CTRL_QUEUE_SIZE];
    uint16_t available_event;
} VringCtrlUsed;

typedef struct {
    uint16_t flags;
    uint16_t index;
    uint16_t ring[VSND_IO_QUEUE_SIZE];
    uint16_t used_event;
} VringIoAvail;

typedef struct {
    uint16_t flags;
    uint16_t index;
    VringUsedElement ring[VSND_IO_QUEUE_SIZE];
    uint16_t available_event;
} VringIoUsed;

typedef struct {
    uint32_t code;
} VirtioSndHdr;

typedef struct {
    uint32_t code;
    uint32_t data;
} VirtioSndEvent;

typedef struct {
    uint32_t code;
    uint32_t start_id;
    uint32_t count;
    uint32_t size;
} VirtioSndQueryInfo;

typedef struct {
    uint32_t hda_fn_nid;
    uint32_t features;
    uint64_t formats;
    uint64_t rates;
    uint8_t  direction;
    uint8_t  channels_min;
    uint8_t  channels_max;
    uint8_t  padding[5];
} VirtioSndPcmInfo;

typedef struct {
    uint32_t code;
    uint32_t stream_id;
    uint32_t buffer_bytes;
    uint32_t period_bytes;
    uint32_t features;
    uint8_t  channels;
    uint8_t  format;
    uint8_t  rate;
    uint8_t  padding;
} VirtioSndPcmSetParams;

typedef struct {
    uint32_t code;
    uint32_t stream_id;
} VirtioSndPcmHdr;

typedef struct {
    uint32_t stream_id;
} VirtioSndPcmXfer;

typedef struct {
    uint32_t status;
    uint32_t latency_bytes;
} VirtioSndPcmStatus;

_Static_assert(sizeof(VirtioSndPcmInfo) == 32U,
               "VirtioSndPcmInfo layout mismatch");
_Static_assert(sizeof(VirtioSndPcmSetParams) == 24U,
               "VirtioSndPcmSetParams layout mismatch");

typedef struct {
    uint32_t handle;
    uint8_t* cpu;
    uint64_t device_address;
    uint32_t byte_length;
    uint32_t sync_generation;
    uint8_t coherent;
} VsndDmaChunk;

typedef struct {
    uint8_t  active;
    uint32_t stream_id;
    uint32_t direction;
    VsndStreamState state;
    uint32_t format;
    uint32_t channels;
    uint32_t rate_hz;
    uint32_t period_bytes;
    uint32_t buffer_bytes;
    uint64_t supported_formats;
    uint64_t supported_rates;
    uint16_t min_channels;
    uint16_t max_channels;

    uint32_t ring_vmo;
    uint8_t* ring_map;
    NevaAudioRingHeaderV1* hdr;
    uint8_t* pcm;

    uint8_t  vol_left;
    uint8_t  vol_right;
    uint8_t  muted;
    uint8_t  slot_busy[VSND_IO_SLOTS];
    uint32_t slot_bytes[VSND_IO_SLOTS];
    uint32_t inflight;
    uint16_t avail_idx;
    uint16_t used_idx;
} VsndStream;

typedef struct {
    uint32_t device_handle;
    uint32_t system_handle;
    uint64_t counter_freq;
    uint64_t counter_epoch;
    uint32_t irq_handle;
    uint32_t irq_event;
    uint32_t irq_generation;
    uint64_t irq_count;
    uint32_t wake_event;
    uint32_t ready_event;
    uint32_t irq_pending;
    int      irq_thread_started;
    uint32_t reset_generation;
    uint32_t version;

    uint8_t  is_pci;
    volatile uint32_t* registers;
    volatile uint8_t* pci_bar0;
    size_t pci_bar0_bytes;
    uint32_t pci_cfg_handle;
    const volatile uint8_t* pci_cfg;
    volatile VirtioPciCommonCfg* pci_common;
    volatile uint8_t* pci_notify_base;
    uint32_t pci_notify_bytes;
    uint32_t pci_notify_off_mult;
    uint16_t pci_queue_notify_off[VIRTIO_SND_VQ_MAX];
    const volatile uint8_t* pci_isr;
    volatile uint8_t* pci_device_cfg;
    uint32_t pci_device_cfg_bytes;

    uint32_t dma_domain;
    VsndDmaChunk ctrl_dma;
    VsndDmaChunk event_dma;
    VsndDmaChunk tx_dma;
    VsndDmaChunk rx_dma;

    uint16_t ctrl_avail_idx;
    uint16_t ctrl_used_idx;
    uint16_t event_used_idx;

    uint32_t cfg_jacks;
    uint32_t cfg_streams;
    uint32_t cfg_chmaps;
    uint32_t cfg_controls;
    uint64_t driver_features;
    uint32_t generation;

    VsndStream tx;
    VsndStream rx;
} VirtioSndDevice;

static VirtioSndDevice g_snd;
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
    neva_log_kv(NEVA_LOG_ERR, "DRV_VIRTIO_SND: stage=", stage);
    return -1;
}

static inline __attribute__((always_inline)) uint32_t reg_read(
    const VirtioSndDevice* dev, uint32_t offset) {
    return dev->registers[offset / sizeof(uint32_t)];
}

static inline __attribute__((always_inline)) void reg_write(
    VirtioSndDevice* dev, uint32_t offset, uint32_t value) {
    dev->registers[offset / sizeof(uint32_t)] = value;
}

static uint32_t pci_cfg_read32(const volatile uint8_t* base, uint32_t offset) {
    uint32_t b0 = (uint32_t)base[offset + 0U];
    uint32_t b1 = (uint32_t)base[offset + 1U];
    uint32_t b2 = (uint32_t)base[offset + 2U];
    uint32_t b3 = (uint32_t)base[offset + 3U];
    return b0 | (b1 << 8) | (b2 << 16) | (b3 << 24);
}

static inline __attribute__((always_inline)) uint32_t transport_snd_cfg_read32(
    const VirtioSndDevice* dev, uint32_t cfg_offset) {
    if (dev->is_pci) {
        if (cfg_offset + 4U > dev->pci_device_cfg_bytes) return 0U;
        return *(const volatile uint32_t*)(dev->pci_device_cfg + cfg_offset);
    }
    return reg_read(dev, VIRTIO_MMIO_CONFIG + cfg_offset);
}

static void transport_notify_queue(VirtioSndDevice* dev, uint32_t queue_index) {
    if (dev->is_pci) {
        if (queue_index >= VIRTIO_SND_VQ_MAX) return;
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

static uint32_t transport_read_ack_isr(VirtioSndDevice* dev) {
    if (dev->is_pci) {
        return (uint32_t)(*dev->pci_isr);
    }
    uint32_t status = reg_read(dev, VIRTIO_MMIO_INTERRUPT_STATUS);
    if (status) reg_write(dev, VIRTIO_MMIO_INTERRUPT_ACK, status);
    return status;
}

static uint8_t transport_get_status(const VirtioSndDevice* dev) {
    if (dev->is_pci) {
        return dev->pci_common->device_status;
    }
    return (uint8_t)reg_read(dev, VIRTIO_MMIO_STATUS);
}

static void transport_set_status(VirtioSndDevice* dev, uint8_t status) {
    if (dev->is_pci) {
        dev->pci_common->device_status = status;
        neva_memory_barrier();
        (void)dev->pci_common->device_status;
    } else {
        reg_write(dev, VIRTIO_MMIO_STATUS, status);
    }
}

static void transport_read_features(VirtioSndDevice* dev,
                                    uint32_t* out_low, uint32_t* out_high) {
    if (dev->is_pci) {
        dev->pci_common->device_feature_select = 0U;
        neva_memory_barrier();
        *out_low = dev->pci_common->device_feature;
        dev->pci_common->device_feature_select = 1U;
        neva_memory_barrier();
        *out_high = dev->pci_common->device_feature;
    } else {
        reg_write(dev, VIRTIO_MMIO_DEVICE_FEATURES_SEL, 0U);
        *out_low = reg_read(dev, VIRTIO_MMIO_DEVICE_FEATURES);
        *out_high = 0U;
        if (dev->version == 2U) {
            reg_write(dev, VIRTIO_MMIO_DEVICE_FEATURES_SEL, 1U);
            *out_high = reg_read(dev, VIRTIO_MMIO_DEVICE_FEATURES);
        }
    }
}

static void transport_write_features(VirtioSndDevice* dev, uint64_t accepted) {
    if (dev->is_pci) {
        dev->pci_common->driver_feature_select = 0U;
        dev->pci_common->driver_feature = (uint32_t)accepted;
        dev->pci_common->driver_feature_select = 1U;
        dev->pci_common->driver_feature = (uint32_t)(accepted >> 32);
        neva_memory_barrier();
    } else {
        reg_write(dev, VIRTIO_MMIO_DRIVER_FEATURES_SEL, 0U);
        reg_write(dev, VIRTIO_MMIO_DRIVER_FEATURES, (uint32_t)accepted);
        if (dev->version == 2U) {
            reg_write(dev, VIRTIO_MMIO_DRIVER_FEATURES_SEL, 1U);
            reg_write(dev, VIRTIO_MMIO_DRIVER_FEATURES,
                      (uint32_t)(accepted >> 32));
        }
    }
}

static int alloc_dma_chunk(VirtioSndDevice* dev, uint32_t byte_length,
                           VsndDmaChunk* out) {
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
        (void)sys_handle_close((uint32_t)buffer);
        return -1;
    }
    int64_t cpu = (int64_t)sys_rpc(
        (uint32_t)buffer, DMA_BUFFER_RPC_MAP_CPU, 0, 0);
    if (cpu <= 0) {
        (void)sys_handle_close((uint32_t)buffer);
        return -1;
    }
    *out = (VsndDmaChunk){
        .handle = (uint32_t)buffer,
        .cpu = (uint8_t*)(uintptr_t)cpu,
        .device_address = info.device_address,
        .byte_length = byte_length,
        .sync_generation = info.sync_generation,
        .coherent = (info.flags & NEVA_DMA_FLAG_COHERENT) != 0U ? 1U : 0U,
    };
    return 0;
}

static void sync_dma_chunk(VsndDmaChunk* chunk, uint32_t offset, uint32_t len,
                           int to_cpu) {
    if (!chunk || !chunk->handle || len == 0U) return;
    if (chunk->coherent) {
        neva_memory_barrier();
        return;
    }
    NevaDmaSyncV1 sync = {
        .magic = NEVA_DMA_SYNC_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(sync),
        .expected_generation = chunk->sync_generation,
        .offset = offset,
        .length = len,
        .flags = 0U,
    };
    uint32_t method = to_cpu ? DMA_BUFFER_RPC_SYNC_FOR_CPU
                             : DMA_BUFFER_RPC_SYNC_FOR_DEVICE;
    if ((NevaStatus)(int64_t)sys_rpc(
            chunk->handle, method,
            (uint64_t)(uintptr_t)&sync, sizeof(sync)) == NEVA_STATUS_OK) {
        chunk->sync_generation++;
    }
}

static uint64_t virtio_snd_now_ns(const VirtioSndDevice* dev) {
    if (!dev || !dev->system_handle) return 0ULL;
    if (dev->counter_freq != 0ULL) {
        uint64_t ticks = 0ULL;
#if defined(__aarch64__)
        uint64_t raw = 0ULL;
        __asm__ volatile("mrs %0, cntpct_el0" : "=r"(raw));
        ticks = raw >= dev->counter_epoch ? (raw - dev->counter_epoch) : 0ULL;
#else
        ticks = sys_rpc(dev->system_handle, SYSTEM_RPC_COUNTER_TICKS, 0, 0);
#endif
        return (ticks / dev->counter_freq) * 1000000000ULL
            + ((ticks % dev->counter_freq) * 1000000000ULL)
                  / dev->counter_freq;
    }
    return sys_rpc(dev->system_handle, SYSTEM_RPC_UPTIME, 0, 0) * 1000000ULL;
}

static int open_and_map_mmio(VirtioSndDevice* dev, uint32_t index,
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

static int setup_pci_mmio_views(VirtioSndDevice* dev, uint32_t mmio_count) {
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
    for (uint32_t step = 0; step < 48U && ptr >= 0x40U && ptr <= 0xECU;
         step++) {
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
    for (uint32_t step = 0; step < 48U && ptr >= 0x40U && ptr <= 0xECU;
         step++) {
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
                           && cap_off + 12U <= dev->pci_bar0_bytes) {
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

static int setup_queue(VirtioSndDevice* dev, uint32_t queue_index,
                       uint32_t queue_size, const VsndDmaChunk* dma,
                       uint32_t desc_offset, uint32_t avail_offset,
                       uint32_t used_offset) {
    uint64_t desc = dma->device_address + desc_offset;
    uint64_t avail = dma->device_address + avail_offset;
    uint64_t used = dma->device_address + used_offset;
    if (dev->is_pci) {
        dev->pci_common->queue_select = (uint16_t)queue_index;
        neva_memory_barrier();
        if (dev->pci_common->queue_size < queue_size) return -1;
        dev->pci_common->queue_size = (uint16_t)queue_size;
        dev->pci_common->queue_msix_vector = 0xFFFFU;
        dev->pci_common->queue_desc_lo = (uint32_t)desc;
        dev->pci_common->queue_desc_hi = (uint32_t)(desc >> 32);
        dev->pci_common->queue_avail_lo = (uint32_t)avail;
        dev->pci_common->queue_avail_hi = (uint32_t)(avail >> 32);
        dev->pci_common->queue_used_lo = (uint32_t)used;
        dev->pci_common->queue_used_hi = (uint32_t)(used >> 32);
        uint16_t noff = dev->pci_common->queue_notify_off;
        if (queue_index >= VIRTIO_SND_VQ_MAX
            || (uint32_t)noff * dev->pci_notify_off_mult + sizeof(uint16_t)
                > dev->pci_notify_bytes) {
            return -1;
        }
        dev->pci_queue_notify_off[queue_index] = noff;
        neva_memory_barrier();
        dev->pci_common->queue_enable = 1U;
        neva_memory_barrier();
        return 0;
    }

    reg_write(dev, VIRTIO_MMIO_QUEUE_SEL, queue_index);
    if (reg_read(dev, VIRTIO_MMIO_QUEUE_NUM_MAX) < queue_size) return -1;
    reg_write(dev, VIRTIO_MMIO_QUEUE_NUM, queue_size);
    if (dev->version == 1U) {
        reg_write(dev, VIRTIO_MMIO_GUEST_PAGE_SIZE, 4096U);
        reg_write(dev, VIRTIO_MMIO_QUEUE_ALIGN, 4096U);
        reg_write(dev, VIRTIO_MMIO_QUEUE_PFN,
                  (uint32_t)(dma->device_address >> 12));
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

static int open_device_resources(VirtioSndDevice* dev) {
    dev->device_handle = startup_handle("device", NEVA_OBJECT_TYPE_DEVICE);
    dev->system_handle = startup_handle("system", 0);
    if (!dev->device_handle) return fail_stage("device-handle");
    if (dev->system_handle) {
        dev->counter_freq = sys_rpc(
            dev->system_handle, SYSTEM_RPC_COUNTER_FREQUENCY, 0, 0);
        dev->counter_epoch = sys_rpc(
            dev->system_handle, SYSTEM_RPC_COUNTER_EPOCH, 0, 0);
    }

    NevaDeviceInfoV1 device_info;
    if ((NevaStatus)(int64_t)sys_rpc(
            dev->device_handle, DEVICE_RPC_QUERY,
            (uint64_t)(uintptr_t)&device_info, sizeof(device_info))
            != NEVA_STATUS_OK
        || device_info.device_class != NEVA_DEVICE_AUDIO
        || device_info.irq_count != 1U || device_info.mmio_count == 0U) {
        return fail_stage("device-query");
    }
    dev->reset_generation = device_info.reset_generation;
    dev->is_pci =
        (device_info.hardware_id == NEVA_HW_ID_VIRTIO_SND_PCI) ? 1U : 0U;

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
    int64_t irq_ev = sys_event_create(0, 1);
    int64_t wake_ev = sys_event_create(0, 1);
    int64_t ready_ev = sys_event_create(0, 1);
    if (irq_ev <= 0 || irq_ev > UINT32_MAX
        || wake_ev <= 0 || wake_ev > UINT32_MAX
        || ready_ev <= 0 || ready_ev > UINT32_MAX) {
        return fail_stage("events");
    }
    dev->irq_event = (uint32_t)irq_ev;
    dev->wake_event = (uint32_t)wake_ev;
    dev->ready_event = (uint32_t)ready_ev;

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
            .length = 0x200U,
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
        .maximum_buffers = 8U,
        .maximum_bytes = 2U * 1024U * 1024U,
    };
    int64_t domain = (int64_t)sys_rpc(
        dev->device_handle, DEVICE_RPC_OPEN_DMA_DOMAIN,
        (uint64_t)(uintptr_t)&create, sizeof(create));
    if (domain <= 0 || domain > UINT32_MAX) return fail_stage("dma-domain");
    dev->dma_domain = (uint32_t)domain;

    if (alloc_dma_chunk(dev, VSND_CTRL_DMA_BYTES, &dev->ctrl_dma) < 0
        || alloc_dma_chunk(dev, VSND_EVENT_DMA_BYTES, &dev->event_dma) < 0
        || alloc_dma_chunk(dev, VSND_IO_DMA_BYTES, &dev->tx_dma) < 0
        || alloc_dma_chunk(dev, VSND_IO_DMA_BYTES, &dev->rx_dma) < 0) {
        return fail_stage("dma-alloc");
    }
    return 0;
}

static void ack_pending_irq(VirtioSndDevice* dev) {
    int ack = 0;
    if (dev->irq_thread_started) {
        ack = __atomic_load_n(&dev->irq_pending, __ATOMIC_ACQUIRE) != 0U;
        if (ack) __atomic_store_n(&dev->irq_pending, 0U, __ATOMIC_RELEASE);
    } else if (dev->irq_handle
               && sys_event_wait(dev->irq_event, 0, EVENT_WAIT_NONBLOCK)
                      == NEVA_STATUS_OK) {
        ack = 1;
    }
    if (dev->irq_handle && ack) {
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
}

static void reap_events(VirtioSndDevice* dev) {
    sync_dma_chunk(&dev->event_dma, VSND_EVENT_USED_OFF,
                   sizeof(VringCtrlUsed), 1);
    VringCtrlUsed* used =
        (VringCtrlUsed*)(dev->event_dma.cpu + VSND_EVENT_USED_OFF);
    VringCtrlAvail* avail =
        (VringCtrlAvail*)(dev->event_dma.cpu + VSND_EVENT_AVAIL_OFF);
    neva_memory_barrier();

    int reposted = 0;
    while (dev->event_used_idx != used->index) {
        VringUsedElement elem =
            used->ring[dev->event_used_idx % VSND_EVENT_QUEUE_SIZE];
        dev->event_used_idx++;
        if (elem.id < VSND_EVENT_QUEUE_SIZE) {
            uint32_t evt_off = VSND_EVENT_BUF_OFF
                + elem.id * sizeof(VirtioSndEvent);
            sync_dma_chunk(&dev->event_dma, evt_off,
                           sizeof(VirtioSndEvent), 1);
            const VirtioSndEvent* evt = (const VirtioSndEvent*)(
                dev->event_dma.cpu + evt_off);
            if (evt->code == VIRTIO_SND_EVT_PCM_XRUN) {
                if (dev->tx.active && evt->data == dev->tx.stream_id
                    && dev->tx.hdr) {
                    dev->tx.hdr->xrun_count++;
                } else if (dev->rx.active && evt->data == dev->rx.stream_id
                           && dev->rx.hdr) {
                    dev->rx.hdr->xrun_count++;
                }
            }
            avail->ring[avail->index % VSND_EVENT_QUEUE_SIZE] =
                (uint16_t)elem.id;
            neva_memory_barrier();
            avail->index++;
            reposted = 1;
        }
    }
    if (reposted) {
        sync_dma_chunk(&dev->event_dma, VSND_EVENT_AVAIL_OFF,
                       sizeof(VringCtrlAvail), 0);
        neva_memory_barrier();
        transport_notify_queue(dev, VIRTIO_SND_VQ_EVENT);
    }
}

static int send_ctrl_cmd(VirtioSndDevice* dev, const void* req,
                         uint32_t req_len, void* resp, uint32_t resp_len) {
    if (req_len == 0U || req_len > 4096U || resp_len < sizeof(VirtioSndHdr)
        || resp_len > 8192U) {
        return -1;
    }
    memcpy(dev->ctrl_dma.cpu + VSND_CTRL_CMD_OFF, req, req_len);
    memset(dev->ctrl_dma.cpu + VSND_CTRL_RESP_OFF, 0, resp_len);

    VringDescriptor* desc =
        (VringDescriptor*)(dev->ctrl_dma.cpu + VSND_CTRL_DESC_OFF);
    VringCtrlAvail* avail =
        (VringCtrlAvail*)(dev->ctrl_dma.cpu + VSND_CTRL_AVAIL_OFF);
    VringCtrlUsed* used =
        (VringCtrlUsed*)(dev->ctrl_dma.cpu + VSND_CTRL_USED_OFF);

    desc[0] = (VringDescriptor){
        .address = dev->ctrl_dma.device_address + VSND_CTRL_CMD_OFF,
        .length = req_len,
        .flags = VRING_DESC_F_NEXT,
        .next = 1U,
    };
    desc[1] = (VringDescriptor){
        .address = dev->ctrl_dma.device_address + VSND_CTRL_RESP_OFF,
        .length = resp_len,
        .flags = VRING_DESC_F_WRITE,
        .next = 0U,
    };

    avail->ring[dev->ctrl_avail_idx % VSND_CTRL_QUEUE_SIZE] = 0U;
    neva_memory_barrier();
    dev->ctrl_avail_idx++;
    avail->index = dev->ctrl_avail_idx;
    // Sync only the exact control command, zeroed response, descriptors, and
    // avail ring instead of flushing the full 64 KiB DMA region.
    sync_dma_chunk(&dev->ctrl_dma, VSND_CTRL_CMD_OFF, req_len, 0);
    sync_dma_chunk(&dev->ctrl_dma, VSND_CTRL_RESP_OFF, resp_len, 0);
    sync_dma_chunk(&dev->ctrl_dma, VSND_CTRL_DESC_OFF,
                   2U * sizeof(VringDescriptor), 0);
    sync_dma_chunk(&dev->ctrl_dma, VSND_CTRL_AVAIL_OFF,
                   sizeof(VringCtrlAvail), 0);
    neva_memory_barrier();
    transport_notify_queue(dev, VIRTIO_SND_VQ_CONTROL);

    // Fast-path check before waiting on IRQ/sleep (avoids 2M-iter full syncs).
    for (uint32_t quick = 0U; quick < 32U; quick++) {
        neva_memory_barrier();
        if (used->index != dev->ctrl_used_idx) break;
    }
    for (uint32_t round = 0U; round < 500U; round++) {
        sync_dma_chunk(&dev->ctrl_dma, VSND_CTRL_USED_OFF,
                       sizeof(VringCtrlUsed), 1);
        neva_memory_barrier();
        if (used->index != dev->ctrl_used_idx) {
            dev->ctrl_used_idx = used->index;
            sync_dma_chunk(&dev->ctrl_dma, VSND_CTRL_RESP_OFF, resp_len, 1);
            memcpy(resp, dev->ctrl_dma.cpu + VSND_CTRL_RESP_OFF, resp_len);
            ack_pending_irq(dev);
            return 0;
        }
        uint32_t wait_ev = dev->irq_thread_started ? dev->wake_event
                                                   : dev->irq_event;
        if (wait_ev && dev->system_handle) {
            uint64_t deadline = virtio_snd_now_ns(dev) + 4000000ULL;
            (void)sys_event_wait(wait_ev, deadline, 0);
            ack_pending_irq(dev);
        } else {
            (void)sys_sleep(1);
        }
    }
    return -1;
}

static uint32_t virtio_formats_to_neva(uint64_t virtio_formats) {
    uint32_t mask = 0U;
    if ((virtio_formats & (1ULL << VIRTIO_SND_PCM_FMT_U8)) != 0ULL) {
        mask |= NEVA_AUDIO_FMT_MASK_U8;
    }
    if ((virtio_formats & (1ULL << VIRTIO_SND_PCM_FMT_S16)) != 0ULL) {
        mask |= NEVA_AUDIO_FMT_MASK_S16_LE;
    }
    if ((virtio_formats & (1ULL << VIRTIO_SND_PCM_FMT_S32)) != 0ULL) {
        mask |= NEVA_AUDIO_FMT_MASK_S32_LE;
    }
    if ((virtio_formats & (1ULL << VIRTIO_SND_PCM_FMT_FLOAT)) != 0ULL) {
        mask |= NEVA_AUDIO_FMT_MASK_FLOAT32_LE;
    }
    if (mask == 0U) mask = NEVA_AUDIO_FMT_MASK_S16_LE;
    return mask;
}

static int neva_fmt_to_virtio(uint32_t fmt, uint8_t* out_vfmt,
                              uint32_t* out_sample_bytes) {
    switch (fmt) {
        case NEVA_AUDIO_FMT_U8:
            *out_vfmt = VIRTIO_SND_PCM_FMT_U8;
            *out_sample_bytes = 1U;
            return 0;
        case NEVA_AUDIO_FMT_S16_LE:
            *out_vfmt = VIRTIO_SND_PCM_FMT_S16;
            *out_sample_bytes = 2U;
            return 0;
        case NEVA_AUDIO_FMT_S32_LE:
            *out_vfmt = VIRTIO_SND_PCM_FMT_S32;
            *out_sample_bytes = 4U;
            return 0;
        case NEVA_AUDIO_FMT_FLOAT32_LE:
            *out_vfmt = VIRTIO_SND_PCM_FMT_FLOAT;
            *out_sample_bytes = 4U;
            return 0;
        default:
            return -1;
    }
}

typedef struct {
    uint32_t hz;
    uint8_t  vrate;
} VsndRateMap;

static const VsndRateMap g_rate_table[] = {
    { 8000U,  VIRTIO_SND_PCM_RATE_8000  },
    { 11025U, VIRTIO_SND_PCM_RATE_11025 },
    { 16000U, VIRTIO_SND_PCM_RATE_16000 },
    { 22050U, VIRTIO_SND_PCM_RATE_22050 },
    { 32000U, VIRTIO_SND_PCM_RATE_32000 },
    { 44100U, VIRTIO_SND_PCM_RATE_44100 },
    { 48000U, VIRTIO_SND_PCM_RATE_48000 },
    { 64000U, VIRTIO_SND_PCM_RATE_64000 },
    { 88200U, VIRTIO_SND_PCM_RATE_88200 },
    { 96000U, VIRTIO_SND_PCM_RATE_96000 },
};

static uint32_t pick_rate(uint64_t supported_rates, uint32_t requested_hz,
                          uint8_t* out_vrate) {
    size_t n = sizeof(g_rate_table) / sizeof(g_rate_table[0]);
    size_t best_idx = 6U; // 48000 Hz fallback
    uint32_t best_diff = UINT32_MAX;
    for (size_t i = 0U; i < n; i++) {
        if (supported_rates != 0ULL
            && (supported_rates & (1ULL << g_rate_table[i].vrate)) == 0ULL) {
            continue;
        }
        uint32_t diff = g_rate_table[i].hz >= requested_hz
            ? g_rate_table[i].hz - requested_hz
            : requested_hz - g_rate_table[i].hz;
        if (diff < best_diff) {
            best_diff = diff;
            best_idx = i;
        }
    }
    *out_vrate = g_rate_table[best_idx].vrate;
    return g_rate_table[best_idx].hz;
}

static void sync_ring_header(VsndStream* s) {
    if (!s->hdr) return;
    s->hdr->magic = NEVA_AUDIO_RING_MAGIC;
    s->hdr->version = NEVA_AUDIO_SERVICE_ABI_VERSION;
    s->hdr->header_size = sizeof(*s->hdr);
    s->hdr->direction = s->direction;
    s->hdr->format = s->format;
    s->hdr->channels = s->channels;
    s->hdr->rate_hz = s->rate_hz;
    s->hdr->period_bytes = s->period_bytes;
    s->hdr->buffer_bytes = s->buffer_bytes;
    s->hdr->ring_capacity = NEVA_AUDIO_RING_PCM_BYTES;
    s->hdr->running = (s->state == VSND_STREAM_RUNNING) ? 1U : 0U;
    neva_memory_barrier();
}

static int alloc_stream_ring(VsndStream* s, uint32_t direction) {
    int64_t vmo = sys_shm_create(NEVA_AUDIO_RING_VMO_BYTES);
    if (vmo <= 0 || vmo > UINT32_MAX) return -1;
    void* mapped = sys_shm_map((uint32_t)vmo);
    if (!mapped || mapped == (void*)-1) {
        (void)sys_handle_close((uint32_t)vmo);
        return -1;
    }
    memset(mapped, 0, NEVA_AUDIO_RING_VMO_BYTES);
    s->ring_vmo = (uint32_t)vmo;
    s->ring_map = (uint8_t*)mapped;
    s->hdr = (NevaAudioRingHeaderV1*)s->ring_map;
    s->pcm = s->ring_map + NEVA_AUDIO_RING_HEADER_BYTES;
    s->direction = direction;
    s->vol_left = 100U;
    s->vol_right = 100U;
    s->muted = 0U;
    return 0;
}

static int send_pcm_simple(VirtioSndDevice* dev, uint32_t code,
                           uint32_t stream_id) {
    VirtioSndPcmHdr cmd = {
        .code = code,
        .stream_id = stream_id,
    };
    VirtioSndHdr resp = {0};
    if (send_ctrl_cmd(dev, &cmd, sizeof(cmd), &resp, sizeof(resp)) < 0) {
        return -1;
    }
    return resp.code == VIRTIO_SND_S_OK ? 0 : -1;
}

static void apply_volume_scale(const VsndStream* s, uint8_t* buf,
                               uint32_t bytes) {
    if (s->muted) {
        uint8_t fill = (s->format == NEVA_AUDIO_FMT_U8) ? 0x80U : 0x00U;
        memset(buf, fill, bytes);
        return;
    }
    uint32_t vl = s->vol_left > 100U ? 100U : s->vol_left;
    uint32_t vr = s->vol_right > 100U ? 100U : s->vol_right;
    if (vl == 100U && vr == 100U) return;

    uint32_t gl = (vl * 32768U) / 100U;
    uint32_t gr = (vr * 32768U) / 100U;
    uint32_t ch = s->channels > 0U ? s->channels : 2U;

    if (s->format == NEVA_AUDIO_FMT_S16_LE) {
        int16_t* samples = (int16_t*)(void*)buf;
        uint32_t n = bytes / 2U;
        if (ch == 2U) {
            uint32_t i = 0U;
            for (; i + 1U < n; i += 2U) {
                int32_t l = ((int32_t)samples[i] * (int32_t)gl) >> 15;
                int32_t r = ((int32_t)samples[i + 1U] * (int32_t)gr) >> 15;
                if (l > 32767) l = 32767;
                else if (l < -32768) l = -32768;
                if (r > 32767) r = 32767;
                else if (r < -32768) r = -32768;
                samples[i] = (int16_t)l;
                samples[i + 1U] = (int16_t)r;
            }
            if (i < n) {
                int32_t l = ((int32_t)samples[i] * (int32_t)gl) >> 15;
                if (l > 32767) l = 32767;
                else if (l < -32768) l = -32768;
                samples[i] = (int16_t)l;
            }
        } else if (ch == 1U) {
            for (uint32_t i = 0U; i < n; i++) {
                int32_t v = ((int32_t)samples[i] * (int32_t)gl) >> 15;
                if (v > 32767) v = 32767;
                else if (v < -32768) v = -32768;
                samples[i] = (int16_t)v;
            }
        } else {
            uint32_t c = 0U;
            for (uint32_t i = 0U; i < n; i++) {
                uint32_t g = (c == 1U) ? gr : gl;
                int32_t v = ((int32_t)samples[i] * (int32_t)g) >> 15;
                if (v > 32767) v = 32767;
                else if (v < -32768) v = -32768;
                samples[i] = (int16_t)v;
                c++;
                if (c == ch) c = 0U;
            }
        }
    } else if (s->format == NEVA_AUDIO_FMT_U8) {
        uint32_t n = bytes;
        uint32_t c = 0U;
        for (uint32_t i = 0U; i < n; i++) {
            uint32_t g = (c == 1U) ? gr : gl;
            int32_t centered = (int32_t)buf[i] - 128;
            int32_t scaled = (centered * (int32_t)g) >> 15;
            int32_t out = scaled + 128;
            if (out > 255) out = 255;
            else if (out < 0) out = 0;
            buf[i] = (uint8_t)out;
            c++;
            if (c == ch) c = 0U;
        }
    } else if (s->format == NEVA_AUDIO_FMT_S32_LE) {
        int32_t* samples = (int32_t*)(void*)buf;
        uint32_t n = bytes / 4U;
        uint32_t c = 0U;
        for (uint32_t i = 0U; i < n; i++) {
            uint32_t g = (c == 1U) ? gr : gl;
            int64_t v = ((int64_t)samples[i] * (int64_t)g) >> 15;
            if (v > INT32_MAX) v = INT32_MAX;
            else if (v < INT32_MIN) v = INT32_MIN;
            samples[i] = (int32_t)v;
            c++;
            if (c == ch) c = 0U;
        }
    }
}

static void ring_copy_out(const uint8_t* ring, uint64_t offset_bytes,
                          uint8_t* dst, uint32_t len) {
    uint32_t pos = (uint32_t)(offset_bytes % NEVA_AUDIO_RING_PCM_BYTES);
    uint32_t first = NEVA_AUDIO_RING_PCM_BYTES - pos;
    if (first >= len) {
        memcpy(dst, ring + pos, len);
    } else {
        memcpy(dst, ring + pos, first);
        memcpy(dst + first, ring, len - first);
    }
}

static void ring_copy_in(uint8_t* ring, uint64_t offset_bytes,
                         const uint8_t* src, uint32_t len) {
    uint32_t pos = (uint32_t)(offset_bytes % NEVA_AUDIO_RING_PCM_BYTES);
    uint32_t first = NEVA_AUDIO_RING_PCM_BYTES - pos;
    if (first >= len) {
        memcpy(ring + pos, src, len);
    } else {
        memcpy(ring + pos, src, first);
        memcpy(ring, src + first, len - first);
    }
}

static void init_stream_descriptors(VirtioSndDevice* dev, VsndStream* s) {
    if (!dev || !s || !s->active || s->period_bytes == 0U) return;
    if (s->direction == NEVA_AUDIO_DIR_PLAYBACK) {
        VringDescriptor* desc =
            (VringDescriptor*)(dev->tx_dma.cpu + VSND_IO_DESC_OFF);
        uint32_t xfer_len = sizeof(VirtioSndPcmXfer) + s->period_bytes;
        uint32_t st_delta = (xfer_len + 63U) & ~63U;
        for (uint32_t slot = 0U; slot < VSND_IO_SLOTS; slot++) {
            uint32_t slot_off = VSND_IO_DATA_OFF + slot * VSND_IO_SLOT_STRIDE;
            uint32_t st_off = slot_off + st_delta;
            VirtioSndPcmXfer* xfer =
                (VirtioSndPcmXfer*)(dev->tx_dma.cpu + slot_off);
            xfer->stream_id = s->stream_id;
            uint16_t d0 = (uint16_t)(slot * 2U);
            uint16_t d1 = (uint16_t)(d0 + 1U);
            desc[d0] = (VringDescriptor){
                .address = dev->tx_dma.device_address + slot_off,
                .length = xfer_len,
                .flags = VRING_DESC_F_NEXT,
                .next = d1,
            };
            desc[d1] = (VringDescriptor){
                .address = dev->tx_dma.device_address + st_off,
                .length = sizeof(VirtioSndPcmStatus),
                .flags = VRING_DESC_F_WRITE,
                .next = 0U,
            };
        }
        sync_dma_chunk(&dev->tx_dma, VSND_IO_DESC_OFF,
                       VSND_IO_SLOTS * 2U * sizeof(VringDescriptor), 0);
    } else {
        VringDescriptor* desc =
            (VringDescriptor*)(dev->rx_dma.cpu + VSND_IO_DESC_OFF);
        uint32_t pcm_len = s->period_bytes;
        uint32_t st_delta = 64U + ((pcm_len + 63U) & ~63U);
        for (uint32_t slot = 0U; slot < VSND_IO_SLOTS; slot++) {
            uint32_t slot_off = VSND_IO_DATA_OFF + slot * VSND_IO_SLOT_STRIDE;
            uint32_t pcm_off = slot_off + 64U;
            uint32_t st_off = slot_off + st_delta;
            VirtioSndPcmXfer* xfer =
                (VirtioSndPcmXfer*)(dev->rx_dma.cpu + slot_off);
            xfer->stream_id = s->stream_id;
            sync_dma_chunk(&dev->rx_dma, slot_off, 64U, 0);
            uint16_t d0 = (uint16_t)(slot * 3U);
            uint16_t d1 = (uint16_t)(d0 + 1U);
            uint16_t d2 = (uint16_t)(d0 + 2U);
            desc[d0] = (VringDescriptor){
                .address = dev->rx_dma.device_address + slot_off,
                .length = sizeof(VirtioSndPcmXfer),
                .flags = VRING_DESC_F_NEXT,
                .next = d1,
            };
            desc[d1] = (VringDescriptor){
                .address = dev->rx_dma.device_address + pcm_off,
                .length = pcm_len,
                .flags = VRING_DESC_F_WRITE | VRING_DESC_F_NEXT,
                .next = d2,
            };
            desc[d2] = (VringDescriptor){
                .address = dev->rx_dma.device_address + st_off,
                .length = sizeof(VirtioSndPcmStatus),
                .flags = VRING_DESC_F_WRITE,
                .next = 0U,
            };
        }
        sync_dma_chunk(&dev->rx_dma, VSND_IO_DESC_OFF,
                       VSND_IO_SLOTS * 3U * sizeof(VringDescriptor), 0);
    }
}

static void reap_tx_used(VirtioSndDevice* dev) {
    VsndStream* tx = &dev->tx;
    if (!tx->active || tx->inflight == 0U) return;

    sync_dma_chunk(&dev->tx_dma, VSND_IO_USED_OFF, sizeof(VringIoUsed), 1);
    VringIoUsed* used = (VringIoUsed*)(dev->tx_dma.cpu + VSND_IO_USED_OFF);
    neva_memory_barrier();

    int any = 0;
    uint32_t xfer_len = sizeof(VirtioSndPcmXfer) + tx->period_bytes;
    uint32_t st_delta = (xfer_len + 63U) & ~63U;
    while (tx->used_idx != used->index) {
        VringUsedElement elem = used->ring[tx->used_idx % VSND_IO_QUEUE_SIZE];
        tx->used_idx++;
        uint32_t slot = elem.id / 2U;
        if (slot < VSND_IO_SLOTS && tx->slot_busy[slot]) {
            uint32_t slot_off = VSND_IO_DATA_OFF + slot * VSND_IO_SLOT_STRIDE;
            uint32_t st_off = slot_off + st_delta;
            sync_dma_chunk(&dev->tx_dma, st_off, sizeof(VirtioSndPcmStatus), 1);
            const VirtioSndPcmStatus* st =
                (const VirtioSndPcmStatus*)(dev->tx_dma.cpu + st_off);
            if (tx->hdr) {
                uint64_t played = __atomic_load_n(&tx->hdr->hw_played_bytes,
                                                  __ATOMIC_RELAXED);
                __atomic_store_n(&tx->hdr->hw_played_bytes,
                                 played + (uint64_t)tx->slot_bytes[slot],
                                 __ATOMIC_RELEASE);
                __atomic_store_n(&tx->hdr->latency_bytes, st->latency_bytes,
                                 __ATOMIC_RELEASE);
            }
            tx->slot_busy[slot] = 0U;
            tx->slot_bytes[slot] = 0U;
            if (tx->inflight > 0U) tx->inflight--;
            any = 1;
        }
    }
    if (any && dev->ready_event) {
        (void)sys_event_signal(dev->ready_event, 1);
    }
}

static void reap_rx_used(VirtioSndDevice* dev) {
    VsndStream* rx = &dev->rx;
    if (!rx->active || rx->inflight == 0U) return;

    sync_dma_chunk(&dev->rx_dma, VSND_IO_USED_OFF, sizeof(VringIoUsed), 1);
    VringIoUsed* used = (VringIoUsed*)(dev->rx_dma.cpu + VSND_IO_USED_OFF);
    neva_memory_barrier();

    int any = 0;
    while (rx->used_idx != used->index) {
        VringUsedElement elem = used->ring[rx->used_idx % VSND_IO_QUEUE_SIZE];
        rx->used_idx++;
        uint32_t slot = elem.id / 3U;
        if (slot < VSND_IO_SLOTS && rx->slot_busy[slot]) {
            uint32_t slot_off = VSND_IO_DATA_OFF + slot * VSND_IO_SLOT_STRIDE;
            uint32_t pcm_off = slot_off + 64U;
            uint32_t pcm_len = rx->slot_bytes[slot];
            uint32_t st_off = pcm_off + ((pcm_len + 63U) & ~63U);
            sync_dma_chunk(&dev->rx_dma, pcm_off,
                           (st_off - pcm_off) + sizeof(VirtioSndPcmStatus), 1);
            const VirtioSndPcmStatus* st =
                (const VirtioSndPcmStatus*)(dev->rx_dma.cpu + st_off);
            if (rx->hdr && rx->pcm && st->status == VIRTIO_SND_S_OK) {
                apply_volume_scale(rx, dev->rx_dma.cpu + pcm_off, pcm_len);
                uint64_t prod = __atomic_load_n(&rx->hdr->producer_bytes,
                                                __ATOMIC_ACQUIRE);
                uint64_t cons = __atomic_load_n(&rx->hdr->consumer_bytes,
                                                __ATOMIC_ACQUIRE);
                uint64_t used_bytes = (prod >= cons) ? (prod - cons) : UINT64_MAX;
                if (used_bytes <= NEVA_AUDIO_RING_PCM_BYTES
                    && pcm_len <= NEVA_AUDIO_RING_PCM_BYTES - used_bytes) {
                    ring_copy_in(rx->pcm, prod, dev->rx_dma.cpu + pcm_off,
                                 pcm_len);
                    __atomic_store_n(&rx->hdr->producer_bytes, prod + pcm_len,
                                     __ATOMIC_RELEASE);
                } else {
                    rx->hdr->xrun_count++;
                }
                __atomic_store_n(&rx->hdr->latency_bytes, st->latency_bytes,
                                 __ATOMIC_RELEASE);
            }
            rx->slot_busy[slot] = 0U;
            rx->slot_bytes[slot] = 0U;
            if (rx->inflight > 0U) rx->inflight--;
            any = 1;
        }
    }
    if (any && dev->ready_event) {
        (void)sys_event_signal(dev->ready_event, 1);
    }
}

static void pump_tx(VirtioSndDevice* dev, int allow_partial) {
    VsndStream* tx = &dev->tx;
    if (!tx->active || !tx->hdr || !tx->pcm) return;
    if (tx->state != VSND_STREAM_PREPARED && tx->state != VSND_STREAM_RUNNING) {
        return;
    }

    reap_tx_used(dev);

    uint32_t max_inflight = tx->buffer_bytes / tx->period_bytes;
    if (max_inflight < 2U) max_inflight = 2U;
    if (max_inflight > VSND_IO_SLOTS) max_inflight = VSND_IO_SLOTS;

    VringIoAvail* avail =
        (VringIoAvail*)(dev->tx_dma.cpu + VSND_IO_AVAIL_OFF);

    int pushed = 0;
    uint32_t send_bytes = tx->period_bytes;
    uint32_t xfer_len = sizeof(VirtioSndPcmXfer) + send_bytes;
    uint32_t st_delta = (xfer_len + 63U) & ~63U;

    while (tx->inflight < max_inflight) {
        uint64_t prod = __atomic_load_n(&tx->hdr->producer_bytes,
                                        __ATOMIC_ACQUIRE);
        uint64_t cons = __atomic_load_n(&tx->hdr->consumer_bytes,
                                        __ATOMIC_ACQUIRE);
        if (prod <= cons) break;
        uint64_t queued = prod - cons;
        if (!allow_partial && queued < tx->period_bytes) break;

        uint32_t take = queued >= tx->period_bytes ? tx->period_bytes
                                                   : (uint32_t)queued;
        uint32_t slot = VSND_IO_SLOTS;
        for (uint32_t i = 0U; i < VSND_IO_SLOTS; i++) {
            if (!tx->slot_busy[i]) {
                slot = i;
                break;
            }
        }
        if (slot >= VSND_IO_SLOTS) break;

        uint32_t slot_off = VSND_IO_DATA_OFF + slot * VSND_IO_SLOT_STRIDE;
        VirtioSndPcmXfer* xfer =
            (VirtioSndPcmXfer*)(dev->tx_dma.cpu + slot_off);
        xfer->stream_id = tx->stream_id;
        uint8_t* dst = dev->tx_dma.cpu + slot_off + sizeof(VirtioSndPcmXfer);
        ring_copy_out(tx->pcm, cons, dst, take);
        if (take < send_bytes) {
            uint8_t sil = (tx->format == NEVA_AUDIO_FMT_U8) ? 0x80U : 0x00U;
            memset(dst + take, sil, send_bytes - take);
        }
        apply_volume_scale(tx, dst, take);

        uint32_t st_off = slot_off + st_delta;
        memset(dev->tx_dma.cpu + st_off, 0, sizeof(VirtioSndPcmStatus));
        // Coalesced sync covering [xfer + pcm + zeroed status].
        sync_dma_chunk(&dev->tx_dma, slot_off, st_delta + 64U, 0);

        uint16_t d0 = (uint16_t)(slot * 2U);
        avail->ring[tx->avail_idx % VSND_IO_QUEUE_SIZE] = d0;
        tx->avail_idx++;

        tx->slot_busy[slot] = 1U;
        tx->slot_bytes[slot] = take;
        tx->inflight++;
        __atomic_store_n(&tx->hdr->consumer_bytes, cons + take,
                         __ATOMIC_RELEASE);
        pushed = 1;
    }

    if (pushed) {
        neva_memory_barrier();
        avail->index = tx->avail_idx;
        sync_dma_chunk(&dev->tx_dma, VSND_IO_AVAIL_OFF, sizeof(VringIoAvail), 0);
        neva_memory_barrier();
        transport_notify_queue(dev, VIRTIO_SND_VQ_TX);
        if (tx->state == VSND_STREAM_PREPARED) {
            if (send_pcm_simple(dev, VIRTIO_SND_R_PCM_START,
                                tx->stream_id) == 0) {
                tx->state = VSND_STREAM_RUNNING;
                sync_ring_header(tx);
            }
        }
        if (dev->ready_event) {
            (void)sys_event_signal(dev->ready_event, 1);
        }
    }
}

static void pump_rx(VirtioSndDevice* dev) {
    VsndStream* rx = &dev->rx;
    if (!rx->active || rx->state != VSND_STREAM_RUNNING) return;

    reap_rx_used(dev);

    VringIoAvail* avail =
        (VringIoAvail*)(dev->rx_dma.cpu + VSND_IO_AVAIL_OFF);

    int pushed = 0;
    uint32_t target_inflight = 4U;
    uint32_t pcm_len = rx->period_bytes;
    uint32_t st_delta = 64U + ((pcm_len + 63U) & ~63U);
    while (rx->inflight < target_inflight) {
        uint32_t slot = VSND_IO_SLOTS;
        for (uint32_t i = 0U; i < VSND_IO_SLOTS; i++) {
            if (!rx->slot_busy[i]) {
                slot = i;
                break;
            }
        }
        if (slot >= VSND_IO_SLOTS) break;

        uint32_t slot_off = VSND_IO_DATA_OFF + slot * VSND_IO_SLOT_STRIDE;
        uint32_t st_off = slot_off + st_delta;
        memset(dev->rx_dma.cpu + st_off, 0, sizeof(VirtioSndPcmStatus));
        sync_dma_chunk(&dev->rx_dma, st_off, 64U, 0);

        uint16_t d0 = (uint16_t)(slot * 3U);
        avail->ring[rx->avail_idx % VSND_IO_QUEUE_SIZE] = d0;
        rx->avail_idx++;

        rx->slot_busy[slot] = 1U;
        rx->slot_bytes[slot] = pcm_len;
        rx->inflight++;
        pushed = 1;
    }
    if (pushed) {
        neva_memory_barrier();
        avail->index = rx->avail_idx;
        sync_dma_chunk(&dev->rx_dma, VSND_IO_AVAIL_OFF, sizeof(VringIoAvail), 0);
        neva_memory_barrier();
        transport_notify_queue(dev, VIRTIO_SND_VQ_RX);
    }
}

static void drain_device_activity(VirtioSndDevice* dev) {
    ack_pending_irq(dev);
    reap_events(dev);
    pump_tx(dev, 0);
    pump_rx(dev);
}

static void wait_io_irq_step(VirtioSndDevice* dev, uint64_t step_ns) {
    uint32_t wait_ev = dev->irq_thread_started ? dev->wake_event
                                               : dev->irq_event;
    if (wait_ev && dev->system_handle) {
        uint64_t deadline = virtio_snd_now_ns(dev) + step_ns;
        (void)sys_event_wait(wait_ev, deadline, 0);
        ack_pending_irq(dev);
    } else {
        (void)sys_sleep(1);
    }
}

static void stop_and_release_stream(VirtioSndDevice* dev, VsndStream* s) {
    if (!s->active) return;
    if (s->state == VSND_STREAM_RUNNING) {
        (void)send_pcm_simple(dev, VIRTIO_SND_R_PCM_STOP, s->stream_id);
        s->state = VSND_STREAM_PREPARED;
    }
    for (uint32_t i = 0U; i < 40U && s->inflight > 0U; i++) {
        ack_pending_irq(dev);
        if (s->direction == NEVA_AUDIO_DIR_PLAYBACK) reap_tx_used(dev);
        else reap_rx_used(dev);
        if (s->inflight > 0U) wait_io_irq_step(dev, 2000000ULL);
    }
    if (s->state == VSND_STREAM_PREPARED) {
        (void)send_pcm_simple(dev, VIRTIO_SND_R_PCM_RELEASE, s->stream_id);
        s->state = VSND_STREAM_IDLE;
    }
    for (uint32_t i = 0U; i < 20U && s->inflight > 0U; i++) {
        ack_pending_irq(dev);
        if (s->direction == NEVA_AUDIO_DIR_PLAYBACK) reap_tx_used(dev);
        else reap_rx_used(dev);
        if (s->inflight > 0U) wait_io_irq_step(dev, 2000000ULL);
    }
    if (s->hdr) {
        __atomic_store_n(&s->hdr->producer_bytes, 0ULL, __ATOMIC_RELEASE);
        __atomic_store_n(&s->hdr->consumer_bytes, 0ULL, __ATOMIC_RELEASE);
        __atomic_store_n(&s->hdr->hw_played_bytes, 0ULL, __ATOMIC_RELEASE);
        __atomic_store_n(&s->hdr->latency_bytes, 0U, __ATOMIC_RELEASE);
        sync_ring_header(s);
    }
}

static int configure_stream(VirtioSndDevice* dev, VsndStream* s,
                            uint32_t format, uint32_t channels,
                            uint32_t rate_hz, uint32_t period_bytes,
                            uint32_t buffer_bytes) {
    if (!s->active) return -1;

    uint8_t vfmt = VIRTIO_SND_PCM_FMT_S16;
    uint32_t sample_bytes = 2U;
    if (neva_fmt_to_virtio(format, &vfmt, &sample_bytes) < 0) {
        format = NEVA_AUDIO_FMT_S16_LE;
        vfmt = VIRTIO_SND_PCM_FMT_S16;
        sample_bytes = 2U;
    }
    if (s->supported_formats != 0ULL
        && (s->supported_formats & (1ULL << vfmt)) == 0ULL) {
        format = NEVA_AUDIO_FMT_S16_LE;
        vfmt = VIRTIO_SND_PCM_FMT_S16;
        sample_bytes = 2U;
    }

    uint16_t min_ch = s->min_channels ? s->min_channels : 1U;
    uint16_t max_ch = s->max_channels ? s->max_channels : 2U;
    if (channels < min_ch) channels = min_ch;
    if (channels > max_ch) channels = max_ch;
    if (channels == 0U) channels = 2U;

    uint8_t vrate = VIRTIO_SND_PCM_RATE_48000;
    uint32_t actual_rate = pick_rate(s->supported_rates,
                                     rate_hz ? rate_hz : 48000U, &vrate);

    uint32_t frame_bytes = channels * sample_bytes;
    if (period_bytes == 0U) period_bytes = NEVA_AUDIO_DEFAULT_PERIOD_BYTES;
    if (period_bytes < VSND_IO_MIN_PERIOD) period_bytes = VSND_IO_MIN_PERIOD;
    if (period_bytes > VSND_IO_MAX_PERIOD) period_bytes = VSND_IO_MAX_PERIOD;
    period_bytes = (period_bytes / frame_bytes) * frame_bytes;
    if (period_bytes < frame_bytes) period_bytes = frame_bytes;

    if (buffer_bytes < period_bytes * 2U) buffer_bytes = period_bytes * 4U;
    uint32_t periods = buffer_bytes / period_bytes;
    if (periods < 2U) periods = 2U;
    if (periods > VSND_IO_SLOTS) periods = VSND_IO_SLOTS;
    buffer_bytes = periods * period_bytes;

    stop_and_release_stream(dev, s);

    VirtioSndPcmSetParams params = {
        .code = VIRTIO_SND_R_PCM_SET_PARAMS,
        .stream_id = s->stream_id,
        .buffer_bytes = buffer_bytes,
        .period_bytes = period_bytes,
        .features = 0U,
        .channels = (uint8_t)channels,
        .format = vfmt,
        .rate = vrate,
        .padding = 0U,
    };
    VirtioSndHdr resp = {0};
    if (send_ctrl_cmd(dev, &params, sizeof(params), &resp, sizeof(resp)) < 0
        || resp.code != VIRTIO_SND_S_OK) {
        return -1;
    }
    s->state = VSND_STREAM_PARAMS_SET;
    if (send_pcm_simple(dev, VIRTIO_SND_R_PCM_PREPARE, s->stream_id) < 0) {
        return -1;
    }
    s->state = VSND_STREAM_PREPARED;
    s->format = format;
    s->channels = channels;
    s->rate_hz = actual_rate;
    s->period_bytes = period_bytes;
    s->buffer_bytes = buffer_bytes;
    init_stream_descriptors(dev, s);
    sync_ring_header(s);
    return 0;
}

static int drain_tx_stream(VirtioSndDevice* dev) {
    VsndStream* tx = &dev->tx;
    if (!tx->active || !tx->hdr) return 0;

    // Snapshot the client's target byte cursor once so a continuously-writing
    // client cannot extend DRAIN indefinitely.
    uint64_t target_prod = __atomic_load_n(&tx->hdr->producer_bytes,
                                           __ATOMIC_ACQUIRE);
    for (uint32_t step = 0U; step < 250U; step++) {
        ack_pending_irq(dev);
        pump_tx(dev, 1);
        reap_tx_used(dev);
        uint64_t cons = __atomic_load_n(&tx->hdr->consumer_bytes,
                                        __ATOMIC_ACQUIRE);
        if (cons >= target_prod && tx->inflight == 0U) {
            break;
        }
        wait_io_irq_step(dev, 4000000ULL);
    }
    return 0;
}

static int probe_streams(VirtioSndDevice* dev) {
    uint32_t nstreams = dev->cfg_streams;
    if (nstreams == 0U) return fail_stage("no-streams");
    if (nstreams > VSND_MAX_STREAMS) nstreams = VSND_MAX_STREAMS;

    struct {
        VirtioSndHdr hdr;
        VirtioSndPcmInfo infos[VSND_MAX_STREAMS];
    } resp;
    memset(&resp, 0, sizeof(resp));

    VirtioSndQueryInfo query = {
        .code = VIRTIO_SND_R_PCM_INFO,
        .start_id = 0U,
        .count = nstreams,
        .size = sizeof(VirtioSndPcmInfo),
    };
    uint32_t resp_len = (uint32_t)(sizeof(VirtioSndHdr)
        + nstreams * sizeof(VirtioSndPcmInfo));
    if (send_ctrl_cmd(dev, &query, sizeof(query), &resp, resp_len) < 0
        || resp.hdr.code != VIRTIO_SND_S_OK) {
        return fail_stage("pcm-info");
    }

    for (uint32_t i = 0U; i < nstreams; i++) {
        const VirtioSndPcmInfo* info = &resp.infos[i];
        if (info->direction == VIRTIO_SND_D_OUTPUT && !dev->tx.active) {
            if (alloc_stream_ring(&dev->tx, NEVA_AUDIO_DIR_PLAYBACK) < 0) {
                return fail_stage("tx-ring");
            }
            dev->tx.active = 1U;
            dev->tx.stream_id = i;
            dev->tx.supported_formats = info->formats;
            dev->tx.supported_rates = info->rates;
            dev->tx.min_channels = info->channels_min;
            dev->tx.max_channels = info->channels_max;
        } else if (info->direction == VIRTIO_SND_D_INPUT && !dev->rx.active) {
            if (alloc_stream_ring(&dev->rx, NEVA_AUDIO_DIR_CAPTURE) < 0) {
                return fail_stage("rx-ring");
            }
            dev->rx.active = 1U;
            dev->rx.stream_id = i;
            dev->rx.supported_formats = info->formats;
            dev->rx.supported_rates = info->rates;
            dev->rx.min_channels = info->channels_min;
            dev->rx.max_channels = info->channels_max;
        }
    }
    if (!dev->tx.active && !dev->rx.active) return fail_stage("no-pcm-dir");

    if (dev->tx.active
        && configure_stream(dev, &dev->tx, NEVA_AUDIO_FMT_S16_LE, 2U, 48000U,
                            NEVA_AUDIO_DEFAULT_PERIOD_BYTES,
                            NEVA_AUDIO_DEFAULT_BUFFER_BYTES) < 0) {
        return fail_stage("tx-default-cfg");
    }
    if (dev->rx.active
        && configure_stream(dev, &dev->rx, NEVA_AUDIO_FMT_S16_LE, 2U, 48000U,
                            NEVA_AUDIO_DEFAULT_PERIOD_BYTES,
                            NEVA_AUDIO_DEFAULT_BUFFER_BYTES) < 0) {
        return fail_stage("rx-default-cfg");
    }
    return 0;
}

static int setup_device(VirtioSndDevice* dev) {
    if (!dev->is_pci) {
        if (reg_read(dev, VIRTIO_MMIO_MAGIC_VALUE) != VIRTIO_MAGIC
            || reg_read(dev, VIRTIO_MMIO_DEVICE_ID) != VIRTIO_DEVICE_SOUND) {
            return fail_stage("magic");
        }
        dev->version = reg_read(dev, VIRTIO_MMIO_VERSION);
        if (dev->version != 1U && dev->version != 2U) {
            return fail_stage("version");
        }
    } else {
        dev->version = 2U;
    }

    transport_set_status(dev, 0U);
    uint8_t status = VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER;
    transport_set_status(dev, status);

    uint32_t f_lo = 0U, f_hi = 0U;
    transport_read_features(dev, &f_lo, &f_hi);
    uint64_t dev_features = ((uint64_t)f_hi << 32) | (uint64_t)f_lo;
    uint64_t accepted = 0ULL;
    if (dev->version == 2U && (dev_features & VIRTIO_F_VERSION_1) != 0ULL) {
        accepted |= VIRTIO_F_VERSION_1;
    }
    if ((dev_features & VIRTIO_SND_F_CTLS) != 0ULL) {
        accepted |= VIRTIO_SND_F_CTLS;
    }
    dev->driver_features = accepted;
    transport_write_features(dev, accepted);

    if (dev->version == 2U) {
        status |= VIRTIO_STATUS_FEATURES_OK;
        transport_set_status(dev, status);
        if ((transport_get_status(dev) & VIRTIO_STATUS_FEATURES_OK) == 0U) {
            transport_set_status(dev, status | VIRTIO_STATUS_FAILED);
            return fail_stage("features");
        }
    }

    dev->cfg_jacks = transport_snd_cfg_read32(dev, 0U);
    dev->cfg_streams = transport_snd_cfg_read32(dev, 4U);
    dev->cfg_chmaps = transport_snd_cfg_read32(dev, 8U);
    dev->cfg_controls = (accepted & VIRTIO_SND_F_CTLS) != 0ULL
        ? transport_snd_cfg_read32(dev, 12U) : 0U;

    if (setup_queue(dev, VIRTIO_SND_VQ_CONTROL, VSND_CTRL_QUEUE_SIZE,
                    &dev->ctrl_dma, VSND_CTRL_DESC_OFF, VSND_CTRL_AVAIL_OFF,
                    VSND_CTRL_USED_OFF) < 0
        || setup_queue(dev, VIRTIO_SND_VQ_EVENT, VSND_EVENT_QUEUE_SIZE,
                       &dev->event_dma, VSND_EVENT_DESC_OFF,
                       VSND_EVENT_AVAIL_OFF, VSND_EVENT_USED_OFF) < 0
        || setup_queue(dev, VIRTIO_SND_VQ_TX, VSND_IO_QUEUE_SIZE,
                       &dev->tx_dma, VSND_IO_DESC_OFF, VSND_IO_AVAIL_OFF,
                       VSND_IO_USED_OFF) < 0
        || setup_queue(dev, VIRTIO_SND_VQ_RX, VSND_IO_QUEUE_SIZE,
                       &dev->rx_dma, VSND_IO_DESC_OFF, VSND_IO_AVAIL_OFF,
                       VSND_IO_USED_OFF) < 0) {
        return fail_stage("queues");
    }

    VringDescriptor* ev_desc =
        (VringDescriptor*)(dev->event_dma.cpu + VSND_EVENT_DESC_OFF);
    VringCtrlAvail* ev_avail =
        (VringCtrlAvail*)(dev->event_dma.cpu + VSND_EVENT_AVAIL_OFF);
    for (uint16_t i = 0U; i < VSND_EVENT_QUEUE_SIZE; i++) {
        ev_desc[i] = (VringDescriptor){
            .address = dev->event_dma.device_address + VSND_EVENT_BUF_OFF
                + (uint64_t)i * sizeof(VirtioSndEvent),
            .length = sizeof(VirtioSndEvent),
            .flags = VRING_DESC_F_WRITE,
            .next = 0U,
        };
        ev_avail->ring[i] = i;
    }
    ev_avail->index = VSND_EVENT_QUEUE_SIZE;
    sync_dma_chunk(&dev->event_dma, VSND_EVENT_DESC_OFF,
                   VSND_EVENT_AVAIL_OFF + sizeof(VringCtrlAvail), 0);

    status |= VIRTIO_STATUS_DRIVER_OK;
    transport_set_status(dev, status);
    transport_notify_queue(dev, VIRTIO_SND_VQ_EVENT);

    dev->generation = 1U;
    return probe_streams(dev);
}

static void virtio_snd_irq_thread(uint64_t arg) {
    VirtioSndDevice* dev = (VirtioSndDevice*)(uintptr_t)arg;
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

static void fill_audio_info(const VirtioSndDevice* dev, NevaAudioInfoV1* info) {
    uint64_t caps = NEVA_AUDIO_CAP_PCM_RING | NEVA_AUDIO_CAP_VOLUME;
    if (dev->tx.active) caps |= NEVA_AUDIO_CAP_PLAYBACK;
    if (dev->rx.active) caps |= NEVA_AUDIO_CAP_CAPTURE;
    const VsndStream* ref = dev->tx.active ? &dev->tx : &dev->rx;

    memset(info, 0, sizeof(*info));
    info->magic = NEVA_AUDIO_INFO_MAGIC;
    info->version = NEVA_AUDIO_SERVICE_ABI_VERSION;
    info->size = sizeof(*info);
    info->generation = dev->generation;
    info->capabilities = caps;
    info->supported_formats = virtio_formats_to_neva(ref->supported_formats);
    info->min_rate_hz = 8000U;
    info->max_rate_hz = 96000U;
    info->min_channels = ref->min_channels ? ref->min_channels : 1U;
    info->max_channels = ref->max_channels ? ref->max_channels : 2U;
    info->tx_streams = dev->tx.active ? 1U : 0U;
    info->rx_streams = dev->rx.active ? 1U : 0U;
    info->ring_pcm_bytes = NEVA_AUDIO_RING_PCM_BYTES;
    info->default_period_bytes = NEVA_AUDIO_DEFAULT_PERIOD_BYTES;
    info->tx_volume_left = dev->tx.vol_left;
    info->tx_volume_right = dev->tx.vol_right;
    info->rx_volume_left = dev->rx.vol_left;
    info->rx_volume_right = dev->rx.vol_right;
    info->tx_muted = dev->tx.muted;
    info->rx_muted = dev->rx.muted;
    memcpy(info->device_name,
           dev->is_pci ? "virtio-snd-pci" : "virtio-snd",
           dev->is_pci ? 15U : 11U);
}

static NevaStatus serve_call(VirtioSndDevice* dev,
                             const NevaServiceInvocation* call,
                             uint32_t* out_handle) {
    *out_handle = NEVA_INVALID_HANDLE;

    if (call->interface_id == NEVA_LOGICAL_DEVICE_INTERFACE_ID
        && call->method == LDEV_RPC_QUERY) {
        if (call->payload_length != sizeof(NevaLogicalDeviceInfoV1)) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaLogicalDeviceInfoV1 linfo = {
            .magic = NEVA_LOGICAL_DEVICE_INFO_MAGIC,
            .version = NEVA_LOGICAL_DEVICE_ABI_VERSION,
            .size = sizeof(linfo),
            .name = "audio0",
            .logical_id = 1ULL,
            .interface_id = NEVA_AUDIO_DRIVER_INTERFACE_ID,
            .capabilities = NEVA_AUDIO_CAPS_MASK,
            .device_class = NEVA_DEVICE_AUDIO,
            .state = NEVA_LDEV_STATE_ONLINE,
            .generation = dev->generation,
        };
        memcpy((void*)(uintptr_t)call->arg0, &linfo, sizeof(linfo));
        return NEVA_STATUS_OK;
    }

    if (call->method == AUDIO_DRIVER_RPC_QUERY) {
        if (call->payload_length != sizeof(NevaAudioInfoV1)) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaAudioInfoV1 info;
        fill_audio_info(dev, &info);
        memcpy((void*)(uintptr_t)call->arg0, &info, sizeof(info));
        return NEVA_STATUS_OK;
    }

    if (call->method == AUDIO_DRIVER_RPC_CONFIGURE) {
        if (call->payload_length != sizeof(NevaAudioConfigureV1)) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaAudioConfigureV1* cfg =
            (NevaAudioConfigureV1*)(uintptr_t)call->arg0;
        if (cfg->magic != NEVA_AUDIO_CFG_MAGIC
            || cfg->version != NEVA_AUDIO_SERVICE_ABI_VERSION
            || cfg->size != sizeof(*cfg)) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        VsndStream* s = (cfg->direction == NEVA_AUDIO_DIR_CAPTURE)
            ? &dev->rx : &dev->tx;
        if (!s->active) return NEVA_STATUS_NOT_SUPPORTED;
        if (configure_stream(dev, s, cfg->format, cfg->channels, cfg->rate_hz,
                             cfg->period_bytes, cfg->buffer_bytes) < 0) {
            return NEVA_STATUS_IO;
        }
        cfg->format = s->format;
        cfg->channels = s->channels;
        cfg->rate_hz = s->rate_hz;
        cfg->period_bytes = s->period_bytes;
        cfg->buffer_bytes = s->buffer_bytes;
        return NEVA_STATUS_OK;
    }

    if (call->method == AUDIO_DRIVER_RPC_OPEN_RING) {
        if (call->payload_length != 0U) return NEVA_STATUS_INVALID_ARGUMENT;
        VsndStream* s = (call->arg0 == NEVA_AUDIO_DIR_CAPTURE)
            ? &dev->rx : &dev->tx;
        if (!s->active || !s->ring_vmo) return NEVA_STATUS_NOT_SUPPORTED;
        uint32_t dup = sys_handle_dup(
            s->ring_vmo,
            HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
                | HANDLE_RIGHT_RPC | HANDLE_RIGHT_TRANSFER);
        if (!dup) return NEVA_STATUS_NO_MEMORY;
        *out_handle = dup;
        return NEVA_STATUS_OK;
    }

    if (call->method == AUDIO_DRIVER_RPC_DUP_EVENT) {
        if (call->payload_length != 0U) return NEVA_STATUS_INVALID_ARGUMENT;
        uint32_t dup = sys_handle_dup(
            dev->ready_event,
            HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC | HANDLE_RIGHT_TRANSFER);
        if (!dup) return NEVA_STATUS_BAD_HANDLE;
        *out_handle = dup;
        return NEVA_STATUS_OK;
    }

    if (call->method == AUDIO_DRIVER_RPC_CONTROL) {
        if (call->payload_length != sizeof(NevaAudioControlV1)) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        const NevaAudioControlV1* ctl =
            (const NevaAudioControlV1*)(uintptr_t)call->arg0;
        if (ctl->magic != NEVA_AUDIO_CTL_MAGIC
            || ctl->version != NEVA_AUDIO_SERVICE_ABI_VERSION
            || ctl->size != sizeof(*ctl)) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        VsndStream* s = (ctl->direction == NEVA_AUDIO_DIR_CAPTURE)
            ? &dev->rx : &dev->tx;
        if (!s->active) return NEVA_STATUS_NOT_SUPPORTED;

        if (ctl->command == NEVA_AUDIO_CMD_START) {
            if (s->state == VSND_STREAM_IDLE
                && configure_stream(dev, s, s->format, s->channels, s->rate_hz,
                                    s->period_bytes, s->buffer_bytes) < 0) {
                return NEVA_STATUS_IO;
            }
            if (s->state == VSND_STREAM_PREPARED) {
                if (send_pcm_simple(dev, VIRTIO_SND_R_PCM_START,
                                    s->stream_id) < 0) {
                    return NEVA_STATUS_IO;
                }
                s->state = VSND_STREAM_RUNNING;
                sync_ring_header(s);
            }
            if (s->direction == NEVA_AUDIO_DIR_PLAYBACK) pump_tx(dev, 0);
            else pump_rx(dev);
            return NEVA_STATUS_OK;
        }
        if (ctl->command == NEVA_AUDIO_CMD_STOP) {
            if (s->state == VSND_STREAM_RUNNING) {
                (void)send_pcm_simple(dev, VIRTIO_SND_R_PCM_STOP, s->stream_id);
                s->state = VSND_STREAM_PREPARED;
                sync_ring_header(s);
            }
            return NEVA_STATUS_OK;
        }
        if (ctl->command == NEVA_AUDIO_CMD_DRAIN) {
            if (s->direction == NEVA_AUDIO_DIR_PLAYBACK) {
                (void)drain_tx_stream(dev);
            }
            return NEVA_STATUS_OK;
        }
        if (ctl->command == NEVA_AUDIO_CMD_RESET) {
            if (configure_stream(dev, s, s->format, s->channels, s->rate_hz,
                                 s->period_bytes, s->buffer_bytes) < 0) {
                return NEVA_STATUS_IO;
            }
            return NEVA_STATUS_OK;
        }
        return NEVA_STATUS_INVALID_ARGUMENT;
    }

    if (call->method == AUDIO_DRIVER_RPC_KICK) {
        if (call->payload_length != 0U) return NEVA_STATUS_INVALID_ARGUMENT;
        uint32_t mask = (uint32_t)call->arg0;
        if (mask == 0U || (mask & (1U << NEVA_AUDIO_DIR_PLAYBACK)) != 0U) {
            pump_tx(dev, 0);
        }
        if ((mask & (1U << NEVA_AUDIO_DIR_CAPTURE)) != 0U) {
            pump_rx(dev);
        }
        return NEVA_STATUS_OK;
    }

    if (call->method == AUDIO_DRIVER_RPC_VOLUME) {
        if (call->payload_length != sizeof(NevaAudioVolumeV1)) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaAudioVolumeV1* vol = (NevaAudioVolumeV1*)(uintptr_t)call->arg0;
        if (vol->magic != NEVA_AUDIO_VOL_MAGIC
            || vol->version != NEVA_AUDIO_SERVICE_ABI_VERSION
            || vol->size != sizeof(*vol)) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        if (vol->set != 0U) {
            dev->tx.vol_left = vol->tx_left > 100U ? 100U : vol->tx_left;
            dev->tx.vol_right = vol->tx_right > 100U ? 100U : vol->tx_right;
            dev->rx.vol_left = vol->rx_left > 100U ? 100U : vol->rx_left;
            dev->rx.vol_right = vol->rx_right > 100U ? 100U : vol->rx_right;
            dev->tx.muted = vol->tx_muted ? 1U : 0U;
            dev->rx.muted = vol->rx_muted ? 1U : 0U;
        } else {
            vol->tx_left = dev->tx.vol_left;
            vol->tx_right = dev->tx.vol_right;
            vol->rx_left = dev->rx.vol_left;
            vol->rx_right = dev->rx.vol_right;
            vol->tx_muted = dev->tx.muted;
            vol->rx_muted = dev->rx.muted;
        }
        return NEVA_STATUS_OK;
    }

    return NEVA_STATUS_NOT_SUPPORTED;
}

void main(void) {
    if (open_device_resources(&g_snd) < 0 || setup_device(&g_snd) < 0) {
        sys_exit(1);
    }

    NevaThreadCreateV1 irq_req = {
        .magic = NEVA_THREAD_CREATE_MAGIC,
        .version = NEVA_THREAD_CREATE_VERSION,
        .size = sizeof(irq_req),
        .entry = (uint64_t)(uintptr_t)virtio_snd_irq_thread,
        .stack = (uint64_t)(uintptr_t)(g_irq_stack + sizeof(g_irq_stack)),
        .arg = (uint64_t)(uintptr_t)&g_snd,
    };
    if (sys_thread_create(&irq_req) > 0) {
        g_snd.irq_thread_started = 1;
    }

    uint32_t binding = bind_port_with_event(g_snd.wake_event);
    if (!binding) binding = neva_activation_bind();
    if (!binding || !notify_ready()) sys_exit(1);
    neva_log_ok("DRV_VIRTIO_SND: ready");

    int need_drain = 1;
    while (1) {
        if (need_drain || !g_snd.irq_thread_started
            || __atomic_load_n(&g_snd.irq_pending, __ATOMIC_ACQUIRE) != 0U) {
            drain_device_activity(&g_snd);
            need_drain = 0;
        }
        uint64_t deadline = NEVA_DEADLINE_INFINITE;
        if (!g_snd.irq_thread_started) {
            deadline = virtio_snd_now_ns(&g_snd) + 8000000ULL;
        }
        NevaServiceInvocation call = sys_service_recv_or_wake(binding, deadline);
        if (call.status == NEVA_STATUS_WOULD_BLOCK
            || call.status == NEVA_STATUS_TIMED_OUT
            || call.status == NEVA_STATUS_CANCELLED) {
            need_drain = 1;
            continue;
        }
        if (call.status != NEVA_STATUS_OK) sys_exit(1);

        uint32_t reply_handle = NEVA_INVALID_HANDLE;
        NevaStatus status = serve_call(&g_snd, &call, &reply_handle);
        if (sys_service_reply(binding, call.invocation,
                              (uint64_t)(int64_t)status, reply_handle)
            != NEVA_STATUS_OK) {
            if (reply_handle) (void)sys_handle_close(reply_handle);
            sys_exit(1);
        }
    }
}
