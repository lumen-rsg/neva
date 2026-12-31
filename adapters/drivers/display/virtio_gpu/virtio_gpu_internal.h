#pragma once

#include "libneva.h"

#include "device_abi.h"
#include "display_service.h"
#include "fbcon.h"
#include "logical_device.h"
#include "pager.h"
#include "service.h"

#include <stddef.h>
#include <stdint.h>

#ifndef NEVA_DMA_FLAG_COHERENT
#define NEVA_DMA_FLAG_COHERENT (1U << 4)
#endif

#define INITD_CONTROL_READY 1U

#define VIRTIO_MAGIC               0x74726976U
#define VIRTIO_DEVICE_GPU          16U
#define VIRTIO_STATUS_ACKNOWLEDGE  1U
#define VIRTIO_STATUS_DRIVER       2U
#define VIRTIO_STATUS_DRIVER_OK    4U
#define VIRTIO_STATUS_FEATURES_OK  8U
#define VIRTIO_STATUS_FAILED       128U
#define VIRTIO_F_VERSION_1         (1ULL << 32)

#define VIRTIO_GPU_F_VIRGL         (1ULL << 0)
#define VIRTIO_GPU_F_EDID          (1ULL << 1)
#define VIRTIO_GPU_F_RESOURCE_BLOB (1ULL << 3)
#define VIRTIO_GPU_F_CONTEXT_INIT  (1ULL << 4)

#define VIRTIO_PCI_CAP_COMMON_CFG        1U
#define VIRTIO_PCI_CAP_NOTIFY_CFG        2U
#define VIRTIO_PCI_CAP_ISR_CFG           3U
#define VIRTIO_PCI_CAP_DEVICE_CFG        4U
#define VIRTIO_PCI_CAP_SHARED_MEMORY_CFG 8U
#define VIRTIO_GPU_SHM_ID_HOST_VISIBLE   1U

typedef struct {
    uint32_t device_feature_select;
    uint32_t device_feature;
    uint32_t driver_feature_select;
    uint32_t driver_feature;
    uint16_t msix_config;
    uint16_t num_queues;
    uint8_t device_status;
    uint8_t config_generation;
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

_Static_assert(sizeof(VirtioPciCommonCfg) == 56U,
               "VirtioPciCommonCfg layout mismatch");
_Static_assert(offsetof(VirtioPciCommonCfg, device_status) == 20U,
               "VirtioPciCommonCfg device_status offset mismatch");
_Static_assert(offsetof(VirtioPciCommonCfg, queue_select) == 22U,
               "VirtioPciCommonCfg queue_select offset mismatch");
_Static_assert(offsetof(VirtioPciCommonCfg, queue_enable) == 28U,
               "VirtioPciCommonCfg queue_enable offset mismatch");
_Static_assert(offsetof(VirtioPciCommonCfg, queue_desc_lo) == 32U,
               "VirtioPciCommonCfg queue_desc_lo offset mismatch");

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

#define VIRTIO_MMIO_QUEUE_DESC_LOW   0x080U
#define VIRTIO_MMIO_QUEUE_DESC_HIGH  0x084U
#define VIRTIO_MMIO_QUEUE_AVAIL_LOW  0x090U
#define VIRTIO_MMIO_QUEUE_AVAIL_HIGH 0x094U
#define VIRTIO_MMIO_QUEUE_USED_LOW   0x0A0U
#define VIRTIO_MMIO_QUEUE_USED_HIGH  0x0A4U

#define VIRTIO_MMIO_INT_VRING  (1U << 0)
#define VIRTIO_MMIO_INT_CONFIG (1U << 1)

#define VIRTIO_GPU_DEV_CFG_EVENTS_READ  0x00U
#define VIRTIO_GPU_DEV_CFG_EVENTS_CLEAR 0x04U
#define VIRTIO_GPU_DEV_CFG_NUM_SCANOUTS 0x08U
#define VIRTIO_GPU_DEV_CFG_NUM_CAPSETS  0x0CU
#define VIRTIO_GPU_EVENT_DISPLAY        (1U << 0)

#define VRING_DESC_F_NEXT  1U
#define VRING_DESC_F_WRITE 2U

#define VGPU_CTRL_QUEUE_SIZE      32U
#define VGPU_CTRL_DMA_BYTES       65536U
#define VGPU_CTRL_DESC_OFFSET     0U
#define VGPU_CTRL_AVAIL_OFFSET    512U
#define VGPU_CTRL_USED_OFFSET     4096U
#define VGPU_CTRL_CMD_OFFSET      8192U
#define VGPU_CTRL_BATCH_MAX       4U
#define VGPU_CTRL_BATCH_STRIDE    1024U
#define VGPU_CTRL_RESP_OFFSET     16384U
#define VGPU_CTRL_ASYNC_SLOTS     4U
#define VGPU_CTRL_ASYNC_DESC_BASE 8U
#define VGPU_CTRL_ASYNC_CMD_BASE  24576U
#define VGPU_CTRL_ASYNC_RESP_BASE 28672U
#define VGPU_CTRL_ASYNC_STRIDE    256U
#define VGPU_3D_ASYNC_SLICE_BYTES (VGPU_3D_CMD_VMO_BYTES / VGPU_CTRL_ASYNC_SLOTS)

#define VGPU_CURSOR_QUEUE_SIZE    16U
#define VGPU_CURSOR_ASYNC_SLOTS   8U
#define VGPU_CURSOR_DMA_BYTES     65536U
#define VGPU_CURSOR_DESC_OFFSET   0U
#define VGPU_CURSOR_AVAIL_OFFSET  256U
#define VGPU_CURSOR_USED_OFFSET   4096U
#define VGPU_CURSOR_CMD_OFFSET    8192U
#define VGPU_CURSOR_CMD_STRIDE    128U
#define VGPU_CURSOR_RESP_OFFSET   16384U
#define VGPU_CURSOR_RESP_STRIDE   64U
#define VGPU_CURSOR_PIXELS_OFFSET 32768U
#define VGPU_CURSOR_BYTES \
    (NEVA_DISPLAY_CURSOR_WIDTH * NEVA_DISPLAY_CURSOR_HEIGHT * 4U)

#define VGPU_SCANOUT_SLOTS        2U
#define VGPU_MAX_FB_CHUNKS        10U
#define VGPU_MIN_WIDTH            64U
#define VGPU_MIN_HEIGHT           64U
#define VGPU_MAX_WIDTH            4096U
#define VGPU_MAX_HEIGHT           2160U
#define VGPU_DEFAULT_WIDTH        1024U
#define VGPU_DEFAULT_HEIGHT       768U

// 3D Virgl engine budgets (lazily allocated only when Virgl 3D is active).
#define VGPU_3D_CMD_VMO_BYTES         (512U * 1024U)
#define VGPU_3D_MAX_CONTEXTS          16U
#define VGPU_3D_PAGE_BYTES            4096U
#define VGPU_3D_SLAB_PAGES            1024U
#define VGPU_3D_SLAB_BYTES            (VGPU_3D_SLAB_PAGES * VGPU_3D_PAGE_BYTES)
#define VGPU_3D_SLAB_WORDS            (VGPU_3D_SLAB_PAGES / 64U)
#define VGPU_3D_MAX_SLABS             10U
#define VGPU_3D_MAX_RESOURCES         512U
#define VGPU_3D_MAX_RESOURCE_EXTENTS  16U
#define VGPU_3D_MAX_RESOURCE_BYTES    (16U * 1024U * 1024U)
#define VGPU_3D_MAX_CAPSETS           8U
#define VGPU_3D_FIRST_RESOURCE_ID     16U
#define VGPU_HOSTMEM_MAX_PAGES        65536U
#define VGPU_HOSTMEM_WORDS            (VGPU_HOSTMEM_MAX_PAGES / 64U)
#define VGPU_HOSTMEM_QUARANTINE_MAX   64U

#define VGPU_DMA_DOMAIN_MAX_BUFFERS \
    (2U + VGPU_SCANOUT_SLOTS * VGPU_MAX_FB_CHUNKS + 1U + VGPU_3D_MAX_SLABS)
#define VGPU_DMA_DOMAIN_MAX_BYTES (128ULL * 1024ULL * 1024ULL)

#define VIRTIO_GPU_CMD_GET_DISPLAY_INFO        0x0100U
#define VIRTIO_GPU_CMD_RESOURCE_CREATE_2D      0x0101U
#define VIRTIO_GPU_CMD_RESOURCE_UNREF          0x0102U
#define VIRTIO_GPU_CMD_SET_SCANOUT             0x0103U
#define VIRTIO_GPU_CMD_RESOURCE_FLUSH          0x0104U
#define VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D     0x0105U
#define VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING 0x0106U
#define VIRTIO_GPU_CMD_RESOURCE_DETACH_BACKING 0x0107U
#define VIRTIO_GPU_CMD_GET_CAPSET_INFO         0x0108U
#define VIRTIO_GPU_CMD_GET_CAPSET              0x0109U
#define VIRTIO_GPU_CMD_GET_EDID                0x010AU

#define VIRTIO_GPU_CMD_CTX_CREATE              0x0200U
#define VIRTIO_GPU_CMD_CTX_DESTROY             0x0201U
#define VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE     0x0202U
#define VIRTIO_GPU_CMD_CTX_DETACH_RESOURCE     0x0203U
#define VIRTIO_GPU_CMD_RESOURCE_CREATE_3D      0x0204U
#define VIRTIO_GPU_CMD_TRANSFER_TO_HOST_3D     0x0205U
#define VIRTIO_GPU_CMD_TRANSFER_FROM_HOST_3D   0x0206U
#define VIRTIO_GPU_CMD_SUBMIT_3D               0x0207U
#define VIRTIO_GPU_CMD_RESOURCE_CREATE_BLOB    0x010CU
#define VIRTIO_GPU_CMD_RESOURCE_MAP_BLOB       0x0208U
#define VIRTIO_GPU_CMD_RESOURCE_UNMAP_BLOB     0x0209U

#define VIRTIO_GPU_CMD_UPDATE_CURSOR           0x0300U
#define VIRTIO_GPU_CMD_MOVE_CURSOR             0x0301U

#define VIRTIO_GPU_RESP_OK_NODATA       0x1100U
#define VIRTIO_GPU_RESP_OK_DISPLAY_INFO 0x1101U
#define VIRTIO_GPU_RESP_OK_CAPSET_INFO  0x1102U
#define VIRTIO_GPU_RESP_OK_CAPSET       0x1103U
#define VIRTIO_GPU_RESP_OK_EDID         0x1104U
#define VIRTIO_GPU_RESP_OK_MAP_INFO     0x1106U

#define VIRTIO_GPU_FLAG_FENCE         (1U << 0)
#define VIRTIO_GPU_FLAG_INFO_RING_IDX (1U << 1)

#define VIRTIO_GPU_BLOB_MEM_HOST3D        0x0002U
#define VIRTIO_GPU_BLOB_FLAG_USE_MAPPABLE 0x0001U

#define VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM 1U
#define VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM 2U
#define VIRTIO_GPU_SCANOUT0_RESOURCE_ID  1U
#define VIRTIO_GPU_SCANOUT1_RESOURCE_ID  2U
#define VIRTIO_GPU_CURSOR_RESOURCE_ID    3U

typedef struct {
    uint64_t address;
    uint32_t length;
    uint16_t flags;
    uint16_t next;
} VringDescriptor;

typedef struct {
    uint16_t flags;
    uint16_t index;
    uint16_t ring[VGPU_CTRL_QUEUE_SIZE];
    uint16_t used_event;
} VringCtrlAvailable;

typedef struct {
    uint32_t id;
    uint32_t length;
} VringUsedElement;

typedef struct {
    uint16_t flags;
    uint16_t index;
    VringUsedElement ring[VGPU_CTRL_QUEUE_SIZE];
    uint16_t available_event;
} VringCtrlUsed;

typedef struct {
    uint16_t flags;
    uint16_t index;
    uint16_t ring[VGPU_CURSOR_QUEUE_SIZE];
    uint16_t used_event;
} VringCursorAvailable;

typedef struct {
    uint16_t flags;
    uint16_t index;
    VringUsedElement ring[VGPU_CURSOR_QUEUE_SIZE];
    uint16_t available_event;
} VringCursorUsed;

typedef struct {
    uint32_t type;
    uint32_t flags;
    uint64_t fence_id;
    uint32_t ctx_id;
    uint8_t ring_idx;
    uint8_t padding[3];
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
    uint32_t padding;
} VirtioGpuResourceUnref;

typedef struct {
    VirtioGpuCtrlHeader header;
    uint32_t resource_id;
    uint32_t nr_entries;
} VirtioGpuResourceAttachBacking;

typedef struct {
    VirtioGpuCtrlHeader header;
    uint32_t resource_id;
    uint32_t padding;
} VirtioGpuResourceDetachBacking;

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
    VirtioGpuCtrlHeader header;
    uint32_t scanout;
    uint32_t padding;
} VirtioGpuGetEdid;

typedef struct {
    VirtioGpuCtrlHeader header;
    uint32_t size;
    uint32_t padding;
    uint8_t edid[1024];
} VirtioGpuRespEdid;

typedef struct {
    uint32_t scanout_id;
    uint32_t x;
    uint32_t y;
    uint32_t padding;
} VirtioGpuCursorPos;

typedef struct {
    VirtioGpuCtrlHeader header;
    VirtioGpuCursorPos pos;
    uint32_t resource_id;
    uint32_t hot_x;
    uint32_t hot_y;
    uint32_t padding;
} VirtioGpuUpdateCursor;

typedef struct {
    VirtioGpuCtrlHeader header;
    uint32_t capset_index;
    uint32_t padding;
} VirtioGpuGetCapsetInfo;

typedef struct {
    VirtioGpuCtrlHeader header;
    uint32_t capset_id;
    uint32_t capset_max_version;
    uint32_t capset_max_size;
    uint32_t padding;
} VirtioGpuRespCapsetInfo;

typedef struct {
    VirtioGpuCtrlHeader header;
    uint32_t capset_id;
    uint32_t capset_version;
} VirtioGpuGetCapset;

typedef struct {
    VirtioGpuCtrlHeader header;
    uint8_t capset_data[NEVA_GPU_CAPSET_DATA_MAX];
} VirtioGpuRespCapset;

typedef struct {
    VirtioGpuCtrlHeader header;
    uint32_t nlen;
    uint32_t context_init;
    char debug_name[64];
} VirtioGpuCtxCreate;

typedef struct {
    VirtioGpuCtrlHeader header;
} VirtioGpuCtxDestroy;

typedef struct {
    VirtioGpuCtrlHeader header;
    uint32_t resource_id;
    uint32_t padding;
} VirtioGpuCtxResource;

typedef struct {
    VirtioGpuCtrlHeader header;
    uint32_t resource_id;
    uint32_t target;
    uint32_t format;
    uint32_t bind;
    uint32_t width;
    uint32_t height;
    uint32_t depth;
    uint32_t array_size;
    uint32_t last_level;
    uint32_t nr_samples;
    uint32_t flags;
    uint32_t padding;
} VirtioGpuResourceCreate3D;

typedef struct {
    uint32_t x;
    uint32_t y;
    uint32_t z;
    uint32_t w;
    uint32_t h;
    uint32_t d;
} VirtioGpuBox;

typedef struct {
    VirtioGpuCtrlHeader header;
    VirtioGpuBox box;
    uint64_t offset;
    uint32_t resource_id;
    uint32_t level;
    uint32_t stride;
    uint32_t layer_stride;
} VirtioGpuTransferHost3D;

typedef struct {
    VirtioGpuCtrlHeader header;
    uint32_t size;
    uint32_t padding;
} VirtioGpuCmdSubmit;

typedef struct {
    VirtioGpuCtrlHeader header;
    uint32_t resource_id;
    uint32_t blob_mem;
    uint32_t blob_flags;
    uint32_t nr_entries;
    uint64_t blob_id;
    uint64_t size;
} VirtioGpuResourceCreateBlob;

typedef struct {
    VirtioGpuCtrlHeader header;
    uint32_t resource_id;
    uint32_t padding;
    uint64_t offset;
} VirtioGpuResourceMapBlob;

typedef struct {
    VirtioGpuCtrlHeader header;
    uint32_t map_info;
    uint32_t padding;
} VirtioGpuRespMapInfo;

typedef struct {
    VirtioGpuCtrlHeader header;
    uint32_t resource_id;
    uint32_t padding;
} VirtioGpuResourceUnmapBlob;

_Static_assert(sizeof(VirtioGpuCtrlHeader) == 24,
               "VirtioGpuCtrlHeader layout mismatch");
_Static_assert(sizeof(VirtioGpuResourceCreateBlob) == 56,
               "VirtioGpuResourceCreateBlob layout mismatch");
_Static_assert(sizeof(VirtioGpuResourceMapBlob) == 40,
               "VirtioGpuResourceMapBlob layout mismatch");
_Static_assert(sizeof(VirtioGpuRespMapInfo) == 32,
               "VirtioGpuRespMapInfo layout mismatch");
_Static_assert(sizeof(VirtioGpuResourceUnmapBlob) == 32,
               "VirtioGpuResourceUnmapBlob layout mismatch");
_Static_assert(sizeof(VirtioGpuRespCapsetInfo) == 40,
               "VirtioGpuRespCapsetInfo layout mismatch");
_Static_assert(sizeof(VirtioGpuCtxCreate) == 96,
               "VirtioGpuCtxCreate layout mismatch");
_Static_assert(sizeof(VirtioGpuCtxResource) == 32,
               "VirtioGpuCtxResource layout mismatch");
_Static_assert(sizeof(VirtioGpuResourceCreate3D) == 72,
               "VirtioGpuResourceCreate3D layout mismatch");
_Static_assert(sizeof(VirtioGpuTransferHost3D) == 72,
               "VirtioGpuTransferHost3D layout mismatch");
_Static_assert(sizeof(VirtioGpuCmdSubmit) == 32,
               "VirtioGpuCmdSubmit layout mismatch");

typedef struct {
    uint32_t handle;
    uint8_t* cpu;
    uint64_t device_address;
    uint32_t byte_length;
    uint32_t sync_generation;
    uint8_t coherent;
} GpuDmaChunk;

typedef struct {
    GpuDmaChunk chunks[VGPU_MAX_FB_CHUNKS];
    uint32_t chunk_count;
    uint32_t vmo;
    uint8_t* cpu;
    uint32_t resource_id;
    uint8_t allocated;
    uint8_t zero_copy;
} GpuScanoutBuffer;

typedef struct {
    const void* cmd;
    uint32_t cmd_len;
    void* resp;
    uint32_t resp_len;
} GpuCtrlBatchItem;

typedef struct {
    uint32_t capset_id;
    uint32_t max_version;
    uint32_t max_size;
    uint8_t valid;
} GpuCapsetDesc;

typedef struct {
    GpuDmaChunk dma;
    uint64_t used_bits[VGPU_3D_SLAB_WORDS];
    uint8_t allocated;
} Gpu3DSlab;

typedef struct {
    uint8_t active;
    uint32_t owner_pid;
    uint32_t ctx_id;
    uint32_t cmd_vmo;
    uint8_t* cmd_cpu;
    uint64_t last_fence_id;
} Gpu3DContext;

typedef struct {
    uint8_t active;
    uint16_t desc_head;
    uint32_t ctx_id;
    uint32_t owner_pid;
    uint64_t fence_id;
} GpuAsyncFenceSlot;

typedef struct {
    uint8_t slab_idx;
    uint16_t start_page;
    uint16_t page_count;
} Gpu3DExtent;

typedef struct {
    uint8_t active;
    uint8_t is_blob;
    uint8_t blob_mapped;
    uint32_t owner_pid;
    uint32_t res_id;
    uint32_t ctx_id;
    uint32_t byte_size;
    uint32_t stride;
    uint32_t blob_mem;
    uint32_t hostmem_start_page;
    uint32_t hostmem_page_count;
    uint32_t hostmem_vmo;
    uint32_t extent_count;
    Gpu3DExtent extents[VGPU_3D_MAX_RESOURCE_EXTENTS];
} Gpu3DResource;

#define VGPU_3D_RES_HASH_SIZE 1024U
#define VGPU_3D_RES_HASH_MASK (VGPU_3D_RES_HASH_SIZE - 1U)

typedef struct {
    uint8_t active;
    uint32_t owner_pid;
    uint32_t start_page;
    uint32_t page_count;
    uint32_t vmo_handle;
} GpuHostmemQuarantine;

typedef struct {
    Gpu3DResource resources[VGPU_3D_MAX_RESOURCES];
    int16_t res_hash[VGPU_3D_RES_HASH_SIZE];
    uint32_t res_hash_tombstones;
    uint64_t hostmem_used_bits[VGPU_HOSTMEM_WORDS];
    uint32_t hostmem_alloc_cursor;
    uint32_t hostmem_quarantine_count;
    GpuHostmemQuarantine hostmem_quarantine[VGPU_HOSTMEM_QUARANTINE_MAX];
} Gpu3DState;

typedef struct {
    volatile uint32_t* registers;
    uint8_t is_pci;
    uint32_t pci_cfg_handle;
    const volatile uint8_t* pci_cfg;
    volatile uint8_t* pci_bar0;
    size_t pci_bar0_bytes;
    volatile VirtioPciCommonCfg* pci_common;
    volatile uint8_t* pci_notify_base;
    uint32_t pci_notify_bytes;
    uint32_t pci_notify_off_mult;
    const volatile uint8_t* pci_isr;
    volatile uint8_t* pci_device_cfg;
    uint16_t pci_queue_notify_off[2];
    uint32_t hostmem_handle;
    uint64_t hostmem_bytes;
    uint8_t hostmem_ready;
    uint8_t blob_supported;
    uint8_t context_init_supported;
    uint32_t device_handle;
    uint32_t system_handle;
    uint64_t counter_freq;
    uint64_t counter_epoch;
    uint32_t dma_domain;
    uint32_t irq_handle;
    uint32_t irq_event;
    uint32_t irq_generation;
    uint64_t irq_count;
    uint32_t reset_generation;
    uint32_t version;
    uint64_t host_features;
    uint8_t edid_supported;
    uint8_t virgl_3d;

    uint32_t vring_event;
    uint32_t vring_waiters;
    uint32_t display_event;
    uint32_t config_changed;
    uint32_t irq_thread_started;

    GpuDmaChunk ctrl_dma;
    uint16_t ctrl_available;
    uint16_t ctrl_used;

    GpuDmaChunk cursor_dma;
    uint16_t cursor_available;
    uint16_t cursor_used;
    uint8_t cursor_slot_busy[VGPU_CURSOR_ASYNC_SLOTS];
    uint32_t cursor_inflight;
    uint32_t cursor_vmo;
    uint8_t* cursor_cpu;
    uint8_t cursor_ready;

    GpuScanoutBuffer fb[VGPU_SCANOUT_SLOTS];
    uint32_t active_scanout_slot;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint64_t fb_bytes;
    uint32_t generation;
    uint64_t flush_count;

    uint32_t num_capsets;
    uint64_t supported_capset_mask;
    GpuCapsetDesc capsets[VGPU_3D_MAX_CAPSETS];
    GpuDmaChunk submit_dma;
    uint64_t next_fence_id;
    uint64_t completed_fence_id;
    uint32_t async_inflight;
    GpuAsyncFenceSlot async_fences[VGPU_CTRL_ASYNC_SLOTS];
    uint32_t next_res_id;
    Gpu3DSlab slabs[VGPU_3D_MAX_SLABS];
    Gpu3DContext contexts[VGPU_3D_MAX_CONTEXTS];
    uint32_t hostmem_total_pages;
    Gpu3DState* gpu3d;

    uint32_t console_handle;
    uint32_t log_event;
    uint32_t wake_event;
    uint32_t stop_event;
    uint64_t log_offset;
    uint64_t fbcon_last_flush_ns;
    uint32_t fbcon_active;
    uint8_t fbcon_dirty_pending;
    int watch_thread_started;
    Fbcon* fbcon;
} VirtioGpuDevice;

int vgpu_alloc_dma_chunk(VirtioGpuDevice* dev, uint32_t byte_length,
                         GpuDmaChunk* out);
void vgpu_sync_dma_chunk(GpuDmaChunk* chunk, uint32_t offset, uint32_t len,
                         int to_cpu);
int vgpu_send_ctrl_cmd_ext(VirtioGpuDevice* dev, const void* cmd,
                           uint32_t cmd_len, uint64_t extra_iova,
                           uint32_t extra_len, void* resp, uint32_t resp_len);
int vgpu_send_ctrl_cmd_batch(VirtioGpuDevice* dev,
                             const GpuCtrlBatchItem* items, uint32_t count);
void vgpu_poll_ctrl_completions(VirtioGpuDevice* dev);
int vgpu_wait_fence(VirtioGpuDevice* dev, uint64_t target_fence,
                    uint32_t ctx_id);
int vgpu_alloc_async_slot(VirtioGpuDevice* dev);
int vgpu_submit_ctrl_cmd_async(VirtioGpuDevice* dev, uint32_t slot,
                               const void* cmd, uint32_t cmd_len,
                               uint64_t extra_iova, uint32_t extra_len,
                               uint32_t ctx_id, uint32_t owner_pid,
                               uint64_t fence_id);

void vgpu_3d_probe_capsets(VirtioGpuDevice* dev);
NevaStatus vgpu_3d_serve_call(VirtioGpuDevice* dev,
                              const NevaServiceInvocation* call,
                              uint32_t* out_handle);
