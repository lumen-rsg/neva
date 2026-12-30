#pragma once

#include "neva_abi.h"

#include <stdint.h>

// Architecture-neutral logical device and DeviceManager port contracts.
// OS services and applications depend only on these logical capabilities and
// never on raw hardware bus, MMIO, IRQ, or DMA delegation details.

#define NEVA_LOGICAL_DEVICE_ABI_VERSION 1U

#define NEVA_DEVICE_MANAGER_INTERFACE_ID 0x4E4556414445564DULL // "NEVADEVM"
#define NEVA_LOGICAL_DEVICE_INTERFACE_ID 0x4E4556414C444556ULL // "NEVALDEV"

#define NEVA_DEVMGR_INFO_MAGIC 0x31494D44U // "DMI1"
#define NEVA_DEVMGR_LIST_MAGIC 0x314C4D44U // "DML1"
#define NEVA_DEVMGR_OPEN_MAGIC 0x314F4D44U // "DMO1"
#define NEVA_LOGICAL_DEVICE_INFO_MAGIC 0x3149444CU // "LDI1"

#define NEVA_LOGICAL_DEVICE_MAX 32U
#define NEVA_LOGICAL_DEVICE_NAME_MAX 32U

typedef enum {
    NEVA_DEVICE_OTHER = 0,
    NEVA_DEVICE_BLOCK = 1,
    NEVA_DEVICE_NETWORK = 2,
    NEVA_DEVICE_DISPLAY = 3,
    NEVA_DEVICE_INPUT = 4,
    NEVA_DEVICE_USB = 5,
    NEVA_DEVICE_AUDIO = 6,
    NEVA_DEVICE_SERIAL = 7,
    NEVA_DEVICE_GPU = 8,
} NevaDeviceClass;

typedef enum {
    NEVA_LDEV_STATE_OFFLINE = 0,
    NEVA_LDEV_STATE_ONLINE = 1,
    NEVA_LDEV_STATE_RESETTING = 2,
    NEVA_LDEV_STATE_REMOVED = 3,
} NevaLogicalDeviceState;

// Network device capability bits (when device_class == NEVA_DEVICE_NETWORK).
#define NEVA_NET_CAP_PACKET_RING (1ULL << 0)
#define NEVA_NET_CAP_LINK_STATE (1ULL << 1)
#define NEVA_NET_CAP_MAC_ADDRESS (1ULL << 2)
#define NEVA_NET_CAPS_MASK \
    (NEVA_NET_CAP_PACKET_RING | NEVA_NET_CAP_LINK_STATE \
     | NEVA_NET_CAP_MAC_ADDRESS)

// Block device capability bits (when device_class == NEVA_DEVICE_BLOCK).
#define NEVA_BLOCK_CAP_READ (1ULL << 0)
#define NEVA_BLOCK_CAP_WRITE (1ULL << 1)
#define NEVA_BLOCK_CAP_FLUSH (1ULL << 2)
#define NEVA_BLOCK_CAP_DISCARD (1ULL << 3)
#define NEVA_BLOCK_CAP_QUEUE_RING (1ULL << 4)
#define NEVA_BLOCK_CAPS_MASK \
    (NEVA_BLOCK_CAP_READ | NEVA_BLOCK_CAP_WRITE | NEVA_BLOCK_CAP_FLUSH \
     | NEVA_BLOCK_CAP_DISCARD | NEVA_BLOCK_CAP_QUEUE_RING)

// Display device capability bits (when device_class == NEVA_DEVICE_DISPLAY).
#define NEVA_DISPLAY_CAP_FRAMEBUFFER (1ULL << 0)
#define NEVA_DISPLAY_CAP_MODESET (1ULL << 1)
#define NEVA_DISPLAY_CAP_PAGE_FLIP (1ULL << 2)
#define NEVA_DISPLAY_CAP_CURSOR (1ULL << 3)
#define NEVA_DISPLAY_CAPS_MASK \
    (NEVA_DISPLAY_CAP_FRAMEBUFFER | NEVA_DISPLAY_CAP_MODESET \
     | NEVA_DISPLAY_CAP_PAGE_FLIP | NEVA_DISPLAY_CAP_CURSOR)

// Input device capability bits (when device_class == NEVA_DEVICE_INPUT).
#define NEVA_INPUT_CAP_KEY (1ULL << 0)
#define NEVA_INPUT_CAP_POINTER_REL (1ULL << 1)
#define NEVA_INPUT_CAP_POINTER_ABS (1ULL << 2)
#define NEVA_INPUT_CAP_WHEEL (1ULL << 3)
#define NEVA_INPUT_CAPS_MASK \
    (NEVA_INPUT_CAP_KEY | NEVA_INPUT_CAP_POINTER_REL \
     | NEVA_INPUT_CAP_POINTER_ABS | NEVA_INPUT_CAP_WHEEL)

// Render-only GPU capability bits (when device_class == NEVA_DEVICE_GPU).
#define NEVA_GPU_CAP_VIRGL_3D (1ULL << 0)
#define NEVA_GPU_CAP_VENUS    (1ULL << 1)
#define NEVA_GPU_CAP_VIDEO    (1ULL << 2)
#define NEVA_GPU_CAPS_MASK \
    (NEVA_GPU_CAP_VIRGL_3D | NEVA_GPU_CAP_VENUS | NEVA_GPU_CAP_VIDEO)

// Audio device capability bits (when device_class == NEVA_DEVICE_AUDIO).
#define NEVA_AUDIO_CAP_PLAYBACK (1ULL << 0)
#define NEVA_AUDIO_CAP_CAPTURE  (1ULL << 1)
#define NEVA_AUDIO_CAP_PCM_RING (1ULL << 2)
#define NEVA_AUDIO_CAP_VOLUME   (1ULL << 3)
#define NEVA_AUDIO_CAPS_MASK \
    (NEVA_AUDIO_CAP_PLAYBACK | NEVA_AUDIO_CAP_CAPTURE \
     | NEVA_AUDIO_CAP_PCM_RING | NEVA_AUDIO_CAP_VOLUME)

typedef enum {
    DEVMGR_RPC_QUERY = 1,
    DEVMGR_RPC_LIST = 2,
    DEVMGR_RPC_OPEN = 3,
} DeviceManagerRpc;

typedef enum {
    LDEV_RPC_QUERY = 1,
} LogicalDeviceRpc;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t generation;
    uint16_t device_count;
    uint16_t maximum_devices;
    uint32_t flags;
    uint32_t reserved0;
    uint64_t reserved1;
} NevaDeviceManagerInfoV1;

// In/out header followed by entry_capacity NevaLogicalDeviceEntryV1 records.
// filter_class == NEVA_DEVICE_OTHER (0) matches all device classes.
typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t expected_generation;
    uint32_t filter_class;
    uint64_t required_capabilities;
    uint16_t start_index;
    uint16_t entry_capacity;
    uint16_t entry_count;
    uint16_t reserved0;
    uint32_t flags;
    uint32_t reserved1;
} NevaDeviceManagerListV1;

typedef struct {
    char name[NEVA_LOGICAL_DEVICE_NAME_MAX];
    uint64_t logical_id;
    uint64_t interface_id;
    uint64_t capabilities;
    uint32_t device_class;
    uint32_t state;
    uint32_t generation;
    uint32_t flags;
    uint64_t reserved;
} NevaLogicalDeviceEntryV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint64_t expected_logical_id;
    uint32_t expected_generation;
    uint32_t requested_rights;
    uint32_t flags;
    uint32_t reserved0;
    uint64_t reserved1;
} NevaDeviceManagerOpenV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    char name[NEVA_LOGICAL_DEVICE_NAME_MAX];
    uint64_t logical_id;
    uint64_t interface_id;
    uint64_t capabilities;
    uint32_t device_class;
    uint32_t state;
    uint32_t generation;
    uint32_t flags;
    uint64_t reserved;
} NevaLogicalDeviceInfoV1;

_Static_assert(sizeof(NevaDeviceManagerInfoV1) == 32,
               "NevaDeviceManagerInfoV1 layout changed");
_Static_assert(sizeof(NevaDeviceManagerListV1) == 40,
               "NevaDeviceManagerListV1 layout changed");
_Static_assert(sizeof(NevaLogicalDeviceEntryV1) == 80,
               "NevaLogicalDeviceEntryV1 layout changed");
_Static_assert(sizeof(NevaDeviceManagerOpenV1) == 40,
               "NevaDeviceManagerOpenV1 layout changed");
_Static_assert(sizeof(NevaLogicalDeviceInfoV1) == 88,
               "NevaLogicalDeviceInfoV1 layout changed");
