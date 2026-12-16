#pragma once

#include "neva_abi.h"

#include <stdint.h>

// Logical display driver port contract (NEVADSP1).
// Hardware-neutral interface exposed by isolated display driver domains
// (e.g., drv-virtio-gpu) to user-space compositors such as waylandd.

#define NEVA_DISPLAY_SERVICE_ABI_VERSION 1U
#define NEVA_DISPLAY_DRIVER_INTERFACE_ID 0x4E45564144535031ULL // "NEVADSP1"

#define NEVA_DISPLAY_INFO_MAGIC      0x31505344U // "DSP1"
#define NEVA_DISPLAY_FLUSH_MAGIC     0x31465344U // "DSF1"
#define NEVA_DISPLAY_MODESET_MAGIC   0x314D5344U // "DSM1"
#define NEVA_DISPLAY_PAGE_FLIP_MAGIC 0x31504644U // "DFP1"
#define NEVA_DISPLAY_CURSOR_MAGIC    0x31435344U // "DSC1"

#define NEVA_GPU_INFO_MAGIC       0x31555047U // "GPU1"
#define NEVA_GPU_CAPSET_MAGIC     0x31435047U // "GPC1"
#define NEVA_GPU_CTX_MAGIC        0x31585047U // "GPX1"
#define NEVA_GPU_CTX_DESTROY_MAGIC 0x31445047U // "GPD1"
#define NEVA_GPU_RES_CREATE_MAGIC 0x31525047U // "GPR1"
#define NEVA_GPU_RES_OP_MAGIC     0x314F5047U // "GPO1"
#define NEVA_GPU_TRANSFER_MAGIC   0x31545047U // "GPT1"
#define NEVA_GPU_SUBMIT_MAGIC      0x31535047U // "GPS1"
#define NEVA_GPU_WAIT_MAGIC        0x31575047U // "GPW1"
#define NEVA_GPU_BLOB_CREATE_MAGIC 0x3142474EU // "NGB1"

#define NEVA_GPU_CAPSET_DATA_MAX          2048U
#define NEVA_GPU_CTX_NAME_MAX             64U
#define NEVA_GPU_XFER_FLAG_USE_VMO_HANDLE (1U << 0)
#define NEVA_GPU_WAIT_FLAG_NONBLOCK       (1U << 0)

#define NEVA_GPU_INFO_FLAG_RESOURCE_BLOB  (1U << 0)
#define NEVA_GPU_INFO_FLAG_CONTEXT_INIT   (1U << 1)
#define NEVA_GPU_INFO_FLAG_HOST_VISIBLE   (1U << 2)

#define NEVA_GPU_SUBMIT_FLAG_RING_IDX     (1U << 0)
#define NEVA_GPU_SUBMIT_RING_IDX_SHIFT    8U
#define NEVA_GPU_SUBMIT_RING_IDX_MASK     0xFFU

#define NEVA_DISPLAY_INFO_FLAG_MODESET        (1U << 0)
#define NEVA_DISPLAY_INFO_FLAG_PAGE_FLIP      (1U << 1)
#define NEVA_DISPLAY_INFO_FLAG_CURSOR         (1U << 2)
#define NEVA_DISPLAY_INFO_FLAG_EDID           (1U << 3)
#define NEVA_DISPLAY_INFO_FLAG_CONFIG_CHANGED (1U << 4)

#define NEVA_DISPLAY_CURSOR_FLAG_ENABLE       (1U << 0)
#define NEVA_DISPLAY_CURSOR_FLAG_UPDATE_IMAGE (1U << 1)
#define NEVA_DISPLAY_CURSOR_FLAG_MOVE_ONLY    (1U << 2)

#define NEVA_DISPLAY_CURSOR_WIDTH  64U
#define NEVA_DISPLAY_CURSOR_HEIGHT 64U

typedef enum {
    NEVA_PIXEL_FORMAT_XRGB8888 = 1U,
    NEVA_PIXEL_FORMAT_ARGB8888 = 2U,
} NevaPixelFormat;

typedef enum {
    DISPLAY_DRIVER_RPC_QUERY         = 1,
    DISPLAY_DRIVER_RPC_OPEN_FB       = 2,
    DISPLAY_DRIVER_RPC_FLUSH         = 3,
    DISPLAY_DRIVER_RPC_DUP_EVENT     = 4,
    DISPLAY_DRIVER_RPC_MODESET       = 5,
    DISPLAY_DRIVER_RPC_PAGE_FLIP     = 6,
    DISPLAY_DRIVER_RPC_OPEN_CURSOR   = 7,
    DISPLAY_DRIVER_RPC_CURSOR_UPDATE = 8,
    GPU_DRIVER_RPC_QUERY                 = 9,
    GPU_DRIVER_RPC_GET_CAPSET            = 10,
    GPU_DRIVER_RPC_CTX_CREATE            = 11,
    GPU_DRIVER_RPC_CTX_DESTROY           = 12,
    GPU_DRIVER_RPC_RESOURCE_CREATE_3D    = 13,
    GPU_DRIVER_RPC_RESOURCE_UNREF        = 14,
    GPU_DRIVER_RPC_RESOURCE_INFO         = 15,
    GPU_DRIVER_RPC_TRANSFER_TO_HOST_3D   = 16,
    GPU_DRIVER_RPC_TRANSFER_FROM_HOST_3D = 17,
    GPU_DRIVER_RPC_SUBMIT_3D             = 18,
    GPU_DRIVER_RPC_WAIT                  = 19,
    GPU_DRIVER_RPC_RESOURCE_CREATE_BLOB  = 20,
} DisplayDriverRpc;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t format;
    uint64_t fb_bytes;
    uint32_t generation;
    uint32_t flags;
    uint64_t flush_count;
} NevaDisplayInfoV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
    uint32_t generation;
} NevaDisplayFlushV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t width;
    uint32_t height;
    uint32_t flags;
    uint32_t expected_generation;
} NevaDisplayModesetV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t buffer_index;
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
    uint32_t generation;
} NevaDisplayPageFlipV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    int32_t x;
    int32_t y;
    uint32_t hot_x;
    uint32_t hot_y;
    uint32_t flags;
    uint32_t generation;
} NevaDisplayCursorV1;

_Static_assert(sizeof(NevaDisplayInfoV1) == 48,
               "NevaDisplayInfoV1 layout changed");
_Static_assert(sizeof(NevaDisplayFlushV1) == 28,
               "NevaDisplayFlushV1 layout changed");
_Static_assert(sizeof(NevaDisplayModesetV1) == 24,
               "NevaDisplayModesetV1 layout changed");
_Static_assert(sizeof(NevaDisplayPageFlipV1) == 32,
               "NevaDisplayPageFlipV1 layout changed");
_Static_assert(sizeof(NevaDisplayCursorV1) == 32,
               "NevaDisplayCursorV1 layout changed");

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t virgl_3d;
    uint32_t num_capsets;
    uint64_t supported_capset_mask;
    uint32_t cmd_vmo_bytes;
    uint32_t max_resource_bytes;
    uint32_t flags;
    uint32_t reserved0;
} NevaGpuInfoV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t capset_id;
    uint32_t capset_version;
    uint32_t data_length;
    uint32_t reserved0;
    uint8_t data[NEVA_GPU_CAPSET_DATA_MAX];
} NevaGpuCapsetV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t ctx_id;
    uint32_t cmd_vmo_bytes;
    uint32_t name_len;
    uint32_t context_init;
    char name[NEVA_GPU_CTX_NAME_MAX];
} NevaGpuCtxCreateV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t ctx_id;
    uint32_t reserved0;
} NevaGpuCtxDestroyV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t ctx_id;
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
    uint32_t byte_size;
    uint32_t res_id;
    uint32_t stride;
    uint32_t allocated_bytes;
    uint32_t reserved0;
} NevaGpuResourceCreate3DV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t ctx_id;
    uint32_t res_id;
    uint32_t stride;
    uint32_t byte_size;
    uint32_t flags;
    uint32_t reserved0;
} NevaGpuResourceOpV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t ctx_id;
    uint32_t res_id;
    uint32_t x;
    uint32_t y;
    uint32_t z;
    uint32_t width;
    uint32_t height;
    uint32_t depth;
    uint32_t level;
    uint32_t stride;
    uint32_t layer_stride;
    uint32_t data_offset;
    uint64_t offset;
    uint32_t data_length;
    uint32_t flags;
} NevaGpuTransfer3DV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t ctx_id;
    uint32_t cmd_offset;
    uint32_t cmd_bytes;
    uint32_t flags;
    uint64_t fence_id;
} NevaGpuSubmit3DV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t ctx_id;
    uint32_t res_id;
    uint64_t fence_id;
    uint32_t flags;
    uint32_t reserved0;
} NevaGpuWaitV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t ctx_id;
    uint32_t blob_mem;
    uint32_t blob_flags;
    uint32_t res_id;
    uint64_t blob_id;
    uint64_t byte_size;
    uint32_t allocated_bytes;
    uint32_t map_info;
} NevaGpuResourceCreateBlobV1;

_Static_assert(sizeof(NevaGpuInfoV1) == 40,
               "NevaGpuInfoV1 layout changed");
_Static_assert(sizeof(NevaGpuCapsetV1) == 2072,
               "NevaGpuCapsetV1 layout changed");
_Static_assert(sizeof(NevaGpuCtxCreateV1) == 88,
               "NevaGpuCtxCreateV1 layout changed");
_Static_assert(sizeof(NevaGpuCtxDestroyV1) == 16,
               "NevaGpuCtxDestroyV1 layout changed");
_Static_assert(sizeof(NevaGpuResourceCreate3DV1) == 72,
               "NevaGpuResourceCreate3DV1 layout changed");
_Static_assert(sizeof(NevaGpuResourceOpV1) == 32,
               "NevaGpuResourceOpV1 layout changed");
_Static_assert(sizeof(NevaGpuTransfer3DV1) == 72,
               "NevaGpuTransfer3DV1 layout changed");
_Static_assert(sizeof(NevaGpuSubmit3DV1) == 32,
               "NevaGpuSubmit3DV1 layout changed");
_Static_assert(sizeof(NevaGpuWaitV1) == 32,
               "NevaGpuWaitV1 layout changed");
_Static_assert(sizeof(NevaGpuResourceCreateBlobV1) == 48,
               "NevaGpuResourceCreateBlobV1 layout changed");
