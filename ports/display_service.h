#pragma once

#include "neva_abi.h"

#include <stdint.h>

// Logical display driver port contract (NEVADSP1).
// Hardware-neutral interface exposed by isolated display driver domains
// (e.g., drv-virtio-gpu) to user-space compositors such as waylandd.

#define NEVA_DISPLAY_SERVICE_ABI_VERSION 1U
#define NEVA_DISPLAY_DRIVER_INTERFACE_ID 0x4E45564144535031ULL // "NEVADSP1"

#define NEVA_DISPLAY_INFO_MAGIC  0x31505344U // "DSP1"
#define NEVA_DISPLAY_FLUSH_MAGIC 0x31465344U // "DSF1"

typedef enum {
    NEVA_PIXEL_FORMAT_XRGB8888 = 1U,
    NEVA_PIXEL_FORMAT_ARGB8888 = 2U,
} NevaPixelFormat;

typedef enum {
    DISPLAY_DRIVER_RPC_QUERY   = 1,
    DISPLAY_DRIVER_RPC_OPEN_FB = 2,
    DISPLAY_DRIVER_RPC_FLUSH   = 3,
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

_Static_assert(sizeof(NevaDisplayInfoV1) == 48,
               "NevaDisplayInfoV1 layout changed");
_Static_assert(sizeof(NevaDisplayFlushV1) == 28,
               "NevaDisplayFlushV1 layout changed");
