#pragma once

#include "neva_abi.h"

#include <stddef.h>
#include <stdint.h>

// Item B block-service protocol carried through RemoteObject capabilities and
// bounded shared-memory queues. This does not replace the transitional EL1
// IBlockDevice interface until B4.

#define NEVA_BLOCK_ABI_VERSION 1U
#define NEVA_BLOCK_VOLUME_INTERFACE_ID 0x4E455641424C4B31ULL // "NEVABLK1"
#define NEVA_BLOCK_QUEUE_INTERFACE_ID 0x4E455641424C5131ULL // "NEVABLQ1"

#define NEVA_BLOCK_VOLUME_MAGIC 0x3156424EU // "NBV1"
#define NEVA_BLOCK_QUEUE_OPEN_MAGIC 0x314F424EU // "NBO1"
#define NEVA_BLOCK_QUEUE_INFO_MAGIC 0x3151424EU // "NBQ1"
#define NEVA_BLOCK_RING_MAGIC 0x3152424EU // "NBR1"
#define NEVA_BLOCK_FLUSH_MAGIC 0x3146424EU // "NBF1"
#define NEVA_BLOCK_DISCARD_MAGIC 0x3144424EU // "NBD1"
#define NEVA_BLOCK_QUEUE_STATS_MAGIC 0x3153424EU // "NBS1"

#define NEVA_BLOCK_QUEUE_DEPTH_MAX 32U
#define NEVA_BLOCK_REQUEST_SECTORS_MAX 128U
#define NEVA_BLOCK_DATA_REGION_MAX (256U * 1024U)

typedef enum {
    BLOCK_VOLUME_RPC_QUERY = 1,
    BLOCK_VOLUME_RPC_OPEN_QUEUE = 2,
    BLOCK_VOLUME_RPC_FLUSH = 3,
    BLOCK_VOLUME_RPC_DISCARD = 4,
    BLOCK_VOLUME_RPC_QUEUE_STATS = 5,
} BlockVolumeRpc;

typedef enum {
    BLOCK_QUEUE_RPC_QUERY = 1,
    BLOCK_QUEUE_RPC_KICK = 2,
    BLOCK_QUEUE_RPC_CLOSE = 3,
} BlockQueueRpc;

typedef enum {
    NEVA_BLOCK_OP_READ = 1,
    NEVA_BLOCK_OP_WRITE = 2,
    NEVA_BLOCK_OP_FLUSH = 3,
    NEVA_BLOCK_OP_DISCARD = 4,
} NevaBlockOpcode;

typedef enum {
    NEVA_BLOCK_STATUS_OK = 0,
    NEVA_BLOCK_STATUS_IO = -1,
    NEVA_BLOCK_STATUS_OUT_OF_RANGE = -2,
    NEVA_BLOCK_STATUS_READ_ONLY = -3,
    NEVA_BLOCK_STATUS_STALE = -4,
    NEVA_BLOCK_STATUS_CANCELLED = -5,
    NEVA_BLOCK_STATUS_INVALID = -6,
} NevaBlockStatus;

#define NEVA_BLOCK_VOLUME_FLAG_READ (1U << 0)
#define NEVA_BLOCK_VOLUME_FLAG_WRITE (1U << 1)
#define NEVA_BLOCK_VOLUME_FLAG_FLUSH (1U << 2)
#define NEVA_BLOCK_VOLUME_FLAG_DISCARD (1U << 3)
#define NEVA_BLOCK_VOLUME_FLAGS_MASK \
    (NEVA_BLOCK_VOLUME_FLAG_READ | NEVA_BLOCK_VOLUME_FLAG_WRITE \
     | NEVA_BLOCK_VOLUME_FLAG_FLUSH | NEVA_BLOCK_VOLUME_FLAG_DISCARD)

#define NEVA_BLOCK_REQUEST_FLAG_FUA (1U << 0)
#define NEVA_BLOCK_REQUEST_FLAGS_MASK NEVA_BLOCK_REQUEST_FLAG_FUA

#define NEVA_BLOCK_QUEUE_FLAG_READ_ONLY (1U << 0)
#define NEVA_BLOCK_QUEUE_FLAGS_MASK NEVA_BLOCK_QUEUE_FLAG_READ_ONLY

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint64_t volume_id;
    uint32_t generation;
    uint32_t flags;
    uint32_t logical_block_size;
    uint32_t physical_block_size;
    uint64_t sector_count;
    uint32_t maximum_request_sectors;
    uint16_t maximum_queue_depth;
    uint16_t reserved0;
    uint64_t reserved[2];
} NevaBlockVolumeInfoV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t request_ring_handle;
    uint32_t data_region_handle;
    uint16_t queue_depth;
    uint16_t reserved0;
    uint32_t maximum_request_sectors;
    uint32_t flags;
    uint32_t reserved1;
} NevaBlockQueueOpenV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint64_t volume_id;
    uint32_t volume_generation;
    uint32_t queue_generation;
    uint16_t queue_depth;
    uint16_t inflight_requests;
    uint32_t maximum_request_sectors;
    uint32_t flags;
    uint64_t charged_bytes;
} NevaBlockQueueInfoV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t expected_volume_generation;
    uint32_t flags;
    uint64_t absolute_deadline_ns;
    uint64_t reserved;
} NevaBlockFlushV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t expected_volume_generation;
    uint32_t flags;
    uint64_t start_sector;
    uint64_t sector_count;
    uint64_t absolute_deadline_ns;
    uint64_t reserved;
} NevaBlockDiscardV1;

// Provider-visible accounting snapshot used for lifecycle supervision and
// exact caller-death reclamation checks.
typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint64_t volume_id;
    uint32_t volume_generation;
    uint16_t active_queues;
    uint16_t inflight_requests;
    uint64_t charged_bytes;
    uint64_t reclaimed_queues;
    uint64_t reserved;
} NevaBlockQueueStatsV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t header_size;
    uint16_t descriptor_size;
    uint16_t queue_depth;
    uint32_t flags;
    uint32_t request_producer;
    uint32_t request_consumer;
    uint32_t completion_producer;
    uint32_t completion_consumer;
    uint32_t queue_generation;
    uint32_t reserved0;
    uint64_t volume_id;
    uint64_t reserved[2];
} NevaBlockRingHeaderV1;

typedef struct {
    uint64_t request_id;
    uint8_t opcode;
    uint8_t flags;
    uint16_t reserved0;
    int32_t status;
    uint64_t start_sector;
    uint32_t sector_count;
    uint32_t data_offset;
    uint32_t data_length;
    uint32_t transferred_bytes;
    uint32_t completion_generation;
    uint32_t reserved1;
    uint64_t user_cookie;
    uint64_t reserved2;
} NevaBlockDescriptorV1;

_Static_assert(sizeof(NevaBlockVolumeInfoV1) == 64,
               "NevaBlockVolumeInfoV1 layout changed");
_Static_assert(sizeof(NevaBlockQueueOpenV1) == 32,
               "NevaBlockQueueOpenV1 layout changed");
_Static_assert(sizeof(NevaBlockQueueInfoV1) == 48,
               "NevaBlockQueueInfoV1 layout changed");
_Static_assert(sizeof(NevaBlockFlushV1) == 32,
               "NevaBlockFlushV1 layout changed");
_Static_assert(sizeof(NevaBlockDiscardV1) == 48,
               "NevaBlockDiscardV1 layout changed");
_Static_assert(sizeof(NevaBlockQueueStatsV1) == 48,
               "NevaBlockQueueStatsV1 layout changed");
_Static_assert(sizeof(NevaBlockRingHeaderV1) == 64,
               "NevaBlockRingHeaderV1 layout changed");
_Static_assert(sizeof(NevaBlockDescriptorV1) == 64,
               "NevaBlockDescriptorV1 layout changed");
