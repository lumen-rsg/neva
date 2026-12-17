#pragma once

#include "neva_abi.h"

#include <stdint.h>

// Logical audio driver port contract (NEVASND1).
// Hardware-neutral PCM streaming and mixer interface exposed by isolated audio
// driver domains (e.g., drv-virtio-snd) to OS services and C library shims.

#define NEVA_AUDIO_SERVICE_ABI_VERSION 1U
#define NEVA_AUDIO_DRIVER_INTERFACE_ID 0x4E455641534E4431ULL // "NEVASND1"

#define NEVA_AUDIO_INFO_MAGIC 0x31445541U // "AUD1"
#define NEVA_AUDIO_CFG_MAGIC  0x31435541U // "AUC1"
#define NEVA_AUDIO_CTL_MAGIC  0x31585541U // "AUX1"
#define NEVA_AUDIO_VOL_MAGIC  0x31565541U // "AUV1"
#define NEVA_AUDIO_RING_MAGIC 0x31525541U // "AUR1"

#define NEVA_AUDIO_DIR_PLAYBACK 0U
#define NEVA_AUDIO_DIR_CAPTURE  1U

#define NEVA_AUDIO_RING_HEADER_BYTES   4096U
#define NEVA_AUDIO_RING_PCM_BYTES      65536U
#define NEVA_AUDIO_RING_VMO_BYTES      (NEVA_AUDIO_RING_HEADER_BYTES + NEVA_AUDIO_RING_PCM_BYTES)
#define NEVA_AUDIO_DEFAULT_PERIOD_BYTES 4096U
#define NEVA_AUDIO_DEFAULT_BUFFER_BYTES 16384U

typedef enum {
    NEVA_AUDIO_FMT_U8         = 1U,
    NEVA_AUDIO_FMT_S16_LE     = 2U,
    NEVA_AUDIO_FMT_S32_LE     = 3U,
    NEVA_AUDIO_FMT_FLOAT32_LE = 4U,
} NevaAudioFormat;

#define NEVA_AUDIO_FMT_MASK_U8         (1U << (NEVA_AUDIO_FMT_U8 - 1U))
#define NEVA_AUDIO_FMT_MASK_S16_LE     (1U << (NEVA_AUDIO_FMT_S16_LE - 1U))
#define NEVA_AUDIO_FMT_MASK_S32_LE     (1U << (NEVA_AUDIO_FMT_S32_LE - 1U))
#define NEVA_AUDIO_FMT_MASK_FLOAT32_LE (1U << (NEVA_AUDIO_FMT_FLOAT32_LE - 1U))

typedef enum {
    NEVA_AUDIO_CMD_START = 1U,
    NEVA_AUDIO_CMD_STOP  = 2U,
    NEVA_AUDIO_CMD_DRAIN = 3U,
    NEVA_AUDIO_CMD_RESET = 4U,
} NevaAudioCommand;

typedef enum {
    AUDIO_DRIVER_RPC_QUERY     = 1,
    AUDIO_DRIVER_RPC_CONFIGURE = 2,
    AUDIO_DRIVER_RPC_OPEN_RING = 3,
    AUDIO_DRIVER_RPC_DUP_EVENT = 4,
    AUDIO_DRIVER_RPC_CONTROL   = 5,
    AUDIO_DRIVER_RPC_KICK      = 6,
    AUDIO_DRIVER_RPC_VOLUME    = 7,
} AudioDriverRpc;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t generation;
    uint32_t supported_formats;
    uint64_t capabilities;
    uint32_t min_rate_hz;
    uint32_t max_rate_hz;
    uint16_t min_channels;
    uint16_t max_channels;
    uint16_t tx_streams;
    uint16_t rx_streams;
    uint32_t ring_pcm_bytes;
    uint32_t default_period_bytes;
    uint8_t  tx_volume_left;
    uint8_t  tx_volume_right;
    uint8_t  rx_volume_left;
    uint8_t  rx_volume_right;
    uint8_t  tx_muted;
    uint8_t  rx_muted;
    uint16_t reserved0;
    char     device_name[32];
} NevaAudioInfoV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t direction;
    uint32_t format;
    uint32_t channels;
    uint32_t rate_hz;
    uint32_t period_bytes;
    uint32_t buffer_bytes;
    uint32_t flags;
    uint32_t reserved0;
} NevaAudioConfigureV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t direction;
    uint32_t command;
    uint32_t flags;
    uint32_t reserved0;
} NevaAudioControlV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint8_t  set;
    uint8_t  tx_left;
    uint8_t  tx_right;
    uint8_t  rx_left;
    uint8_t  rx_right;
    uint8_t  tx_muted;
    uint8_t  rx_muted;
    uint8_t  reserved0;
    uint64_t reserved1;
} NevaAudioVolumeV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t header_size;
    uint32_t direction;
    uint32_t format;
    uint32_t channels;
    uint32_t rate_hz;
    uint32_t period_bytes;
    uint32_t buffer_bytes;
    uint32_t ring_capacity;
    uint32_t running;
    uint32_t xrun_count;
    uint32_t latency_bytes;
    uint64_t producer_bytes;
    uint64_t consumer_bytes;
    uint64_t hw_played_bytes;
    uint64_t reserved0;
} NevaAudioRingHeaderV1;

_Static_assert(sizeof(NevaAudioInfoV1) == 88U,
               "NevaAudioInfoV1 layout changed");
_Static_assert(sizeof(NevaAudioConfigureV1) == 40U,
               "NevaAudioConfigureV1 layout changed");
_Static_assert(sizeof(NevaAudioControlV1) == 24U,
               "NevaAudioControlV1 layout changed");
_Static_assert(sizeof(NevaAudioVolumeV1) == 24U,
               "NevaAudioVolumeV1 layout changed");
_Static_assert(sizeof(NevaAudioRingHeaderV1) == 80U,
               "NevaAudioRingHeaderV1 layout changed");
