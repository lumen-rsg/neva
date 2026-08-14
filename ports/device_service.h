#pragma once

#include "neva_abi.h"

#include <stdint.h>

// B7 bulk device-service ABI. Control messages stay register-sized while
// packet data lives in a persistent shared region with bounded producer and
// consumer counters. The driver validates every counter and descriptor before
// touching device-owned DMA memory.

#define NEVA_DEVICE_SERVICE_ABI_VERSION 1U
#define NEVA_NET_DRIVER_INTERFACE_ID 0x4E4556414E455431ULL // "NEVANET1"

#define NEVA_PACKET_RING_MAGIC 0x3152504EU // "NPR1"
#define NEVA_PACKET_RING_OPEN_MAGIC 0x314F504EU // "NPO1"
#define NEVA_NET_DRIVER_INFO_MAGIC 0x31494E4EU // "NNI1"

#define NEVA_PACKET_RING_DEPTH 16U
#define NEVA_PACKET_BYTES_MAX 1514U
#define NEVA_PACKET_RING_BYTES 65536U

typedef enum {
    NET_DRIVER_RPC_QUERY = 1,
    NET_DRIVER_RPC_OPEN_RING = 2,
    NET_DRIVER_RPC_KICK = 3,
    NET_DRIVER_RPC_CLOSE = 4,
} NetDriverRpc;

#define NEVA_PACKET_FLAG_TX (1U << 0)
#define NEVA_PACKET_FLAG_RX (1U << 1)
#define NEVA_PACKET_FLAGS_MASK (NEVA_PACKET_FLAG_TX | NEVA_PACKET_FLAG_RX)

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t generation;
    uint32_t reset_generation;
    uint32_t flags;
    uint32_t maximum_packet_bytes;
    uint8_t mac[6];
    uint8_t link_up;
    uint8_t reserved0;
    uint64_t tx_packets;
    uint64_t rx_packets;
    uint64_t rejected_packets;
} NevaNetDriverInfoV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t ring_handle;
    uint32_t event_handle;
    uint16_t queue_depth;
    uint16_t maximum_packet_bytes;
    uint32_t expected_generation;
    uint32_t flags;
    uint64_t reserved[2];
} NevaPacketRingOpenV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t header_size;
    uint16_t descriptor_size;
    uint16_t queue_depth;
    uint32_t generation;
    uint32_t flags;
    uint32_t tx_producer;
    uint32_t tx_consumer;
    uint32_t rx_producer;
    uint32_t rx_consumer;
    uint32_t reserved0;
    uint64_t driver_epoch;
    uint64_t reserved[2];
} NevaPacketRingHeaderV1;

typedef struct {
    uint32_t packet_id;
    uint16_t length;
    uint16_t flags;
    uint32_t data_offset;
    int32_t status;
    uint32_t completion_generation;
    uint32_t reserved0;
    uint64_t reserved1;
} NevaPacketDescriptorV1;

_Static_assert(sizeof(NevaNetDriverInfoV1) == 56,
               "NevaNetDriverInfoV1 layout changed");
_Static_assert(sizeof(NevaPacketRingOpenV1) == 48,
               "NevaPacketRingOpenV1 layout changed");
_Static_assert(sizeof(NevaPacketRingHeaderV1) == 64,
               "NevaPacketRingHeaderV1 layout changed");
_Static_assert(sizeof(NevaPacketDescriptorV1) == 32,
               "NevaPacketDescriptorV1 layout changed");

static inline uint32_t neva_packet_tx_data_offset(uint32_t slot) {
    return 4096U + slot * 1536U;
}

static inline uint32_t neva_packet_rx_data_offset(uint32_t slot) {
    return 4096U + NEVA_PACKET_RING_DEPTH * 1536U + slot * 1536U;
}
