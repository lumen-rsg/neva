#pragma once

#include "neva_abi.h"

// Anonymous bounded transport, not a pathname or a POSIX descriptor. Endpoint
// lifetime follows capabilities; readiness Events never own an endpoint.
#define NEVA_BYTE_STREAM_CAPACITY 4096U
#define NEVA_BYTE_STREAM_IO_MAX 512U

typedef enum {
    BYTE_STREAM_RPC_READ = 1,
    BYTE_STREAM_RPC_WRITE = 2,
    // Snapshot a one-shot broadcast Event BEFORE retrying nonblocking I/O.
    // Wait only if the retry returns WOULD_BLOCK. Close the snapshot afterward.
    BYTE_STREAM_RPC_DUP_CHANGE_EVENT = 3,
} ByteStreamRpc;
