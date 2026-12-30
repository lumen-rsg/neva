#pragma once

#include "neva_abi.h"

// Anonymous bounded transport, not a pathname or a POSIX descriptor. Endpoint
// lifetime follows capabilities; readiness Events never own an endpoint.
#define NEVA_BYTE_STREAM_CAPACITY 32768U
#define NEVA_BYTE_STREAM_IO_MAX 4096U
#define NEVA_BYTE_STREAM_HANDLE_CAP 64U

#define NEVA_BYTE_STREAM_READABLE            (1U << 0)
#define NEVA_BYTE_STREAM_WRITABLE            (1U << 1)
#define NEVA_BYTE_STREAM_PEER_CLOSED         (1U << 2)
#define NEVA_BYTE_STREAM_HANDLE_READY        (1U << 3)
#define NEVA_BYTE_STREAM_AT_HANDLE_BOUNDARY  (1U << 4)

typedef enum {
    BYTE_STREAM_RPC_READ = 1,
    BYTE_STREAM_RPC_WRITE = 2,
    // Snapshot a one-shot broadcast Event BEFORE retrying nonblocking I/O.
    // Wait only if the retry returns WOULD_BLOCK. Close the snapshot afterward.
    BYTE_STREAM_RPC_DUP_CHANGE_EVENT = 3,
    BYTE_STREAM_RPC_QUERY = 4,
    BYTE_STREAM_RPC_SEND_HANDLE = 5,
    BYTE_STREAM_RPC_RECV_HANDLE = 6,
    BYTE_STREAM_RPC_READABLE_BYTES = 7,
    BYTE_STREAM_RPC_STAGE_HANDLE = 8,
    BYTE_STREAM_RPC_DISCARD_STAGED = 9,
    BYTE_STREAM_RPC_PEER_CRED = 10,
} ByteStreamRpc;

#define NEVA_BYTE_STREAM_PEER_CRED_MAGIC 0x31435342U // "BSC1"
#define NEVA_BYTE_STREAM_PEER_CRED_VERSION 1U

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t pid;
    uint16_t uid;
    uint16_t gid;
    uint16_t euid;
    uint16_t egid;
    uint32_t reserved;
} NevaByteStreamPeerCredV1;

_Static_assert(sizeof(NevaByteStreamPeerCredV1) == 24,
               "NevaByteStreamPeerCredV1 layout changed");
