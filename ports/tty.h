#pragma once

#include "neva_abi.h"

#include <stdint.h>

// Frozen C8 terminal service ABI. The kernel transports these typed remotes;
// line discipline and terminal policy remain in supervised EL0 ttyd.
#define NEVA_TTY_ABI_VERSION 1U

#define NEVA_TTY_CONTROLLER_INTERFACE_ID 0x4E45564154545931ULL // "NEVATTY1"
#define NEVA_PTY_MASTER_INTERFACE_ID     0x4E45564150544D31ULL // "NEVAPTM1"
#define NEVA_PTY_SLAVE_INTERFACE_ID      0x4E45564150545331ULL // "NEVAPTS1"

#define NEVA_TTY_INFO_MAGIC       0x3159544EU // "NTY1"
#define NEVA_TTY_CONTROL_MAGIC    0x3143544EU // "NTC1"
#define NEVA_TTY_ATTRIBUTES_MAGIC 0x3141544EU // "NTA1"

#define NEVA_TTY_MAX_PAIRS 8U
#define NEVA_TTY_INPUT_CAPACITY 256U
#define NEVA_TTY_OUTPUT_CAPACITY 512U
#define NEVA_TTY_IO_MAX 512U
#define NEVA_TTY_MASTER_LEASE_MS 500U

// OPEN_UART arg0: the session manager retains control and delegates a client
// remote without direct SET_FOREGROUND rights to its shell and descendants.
#define NEVA_TTY_OPEN_CLIENT 1U

typedef enum {
    TTY_CONTROLLER_RPC_QUERY = 1,
    TTY_CONTROLLER_RPC_OPEN_UART = 2,
    TTY_CONTROLLER_RPC_CREATE_PTY = 3,
} NevaTtyControllerRpc;

typedef enum {
    PTY_MASTER_RPC_QUERY = 1,
    PTY_MASTER_RPC_OPEN_SLAVE = 2,
    PTY_MASTER_RPC_WRITE_INPUT = 3,
    PTY_MASTER_RPC_READ_OUTPUT = 4,
    PTY_MASTER_RPC_SET_WINDOW = 5,
    PTY_MASTER_RPC_HANGUP = 6,
    PTY_MASTER_RPC_HEARTBEAT = 7,
    PTY_MASTER_RPC_DUP_STATE_EVENT = 8,
    PTY_MASTER_RPC_QUERY_STATS = 9,
} NevaPtyMasterRpc;

typedef enum {
    PTY_SLAVE_RPC_QUERY = 1,
    PTY_SLAVE_RPC_READ = 2,
    PTY_SLAVE_RPC_WRITE = 3,
    PTY_SLAVE_RPC_DUP_STATE_EVENT = 4,
    PTY_SLAVE_RPC_GET_ATTRIBUTES = 5,
    PTY_SLAVE_RPC_SET_ATTRIBUTES = 6,
    PTY_SLAVE_RPC_GET_WINDOW = 7,
    PTY_SLAVE_RPC_SET_FOREGROUND = 8,
    PTY_SLAVE_RPC_HANGUP = 9,
    PTY_SLAVE_RPC_QUERY_STATS = 10,
    PTY_SLAVE_RPC_GET_FOREGROUND = 11,
    // Copies the retained owner's generation-stamped ProcessGroup info.
    PTY_SLAVE_RPC_GET_FOREGROUND_INFO = 12,
} NevaPtySlaveRpc;

// QUERY_STATS returns two saturating backpressure counters without exposing
// service addresses: input rejects in the high word, output rejects in low.
#define NEVA_TTY_STATS_PACK(input_rejects, output_rejects) \
    (((uint64_t)(uint32_t)(input_rejects) << 32) \
     | (uint64_t)(uint32_t)(output_rejects))
#define NEVA_TTY_STATS_INPUT(value) ((uint32_t)((value) >> 32))
#define NEVA_TTY_STATS_OUTPUT(value) ((uint32_t)(value))

#define NEVA_TTY_FLAG_CANONICAL (1U << 0)
#define NEVA_TTY_FLAG_ECHO      (1U << 1)
#define NEVA_TTY_FLAG_SIGNALS   (1U << 2)
#define NEVA_TTY_FLAG_TOSTOP    (1U << 3)
#define NEVA_TTY_FLAGS_MASK (NEVA_TTY_FLAG_CANONICAL | NEVA_TTY_FLAG_ECHO \
                             | NEVA_TTY_FLAG_SIGNALS | NEVA_TTY_FLAG_TOSTOP)

#define NEVA_TTY_STATE_HUNG_UP (1U << 0)
#define NEVA_TTY_STATE_UART    (1U << 1)
#define NEVA_TTY_STATE_FOREGROUND (1U << 2)
#define NEVA_TTY_STATE_MASK (NEVA_TTY_STATE_HUNG_UP | NEVA_TTY_STATE_UART \
                             | NEVA_TTY_STATE_FOREGROUND)

#define NEVA_TTY_DEFAULT_ERASE 0x7FU
#define NEVA_TTY_DEFAULT_KILL  0x15U
#define NEVA_TTY_DEFAULT_EOF   0x04U
#define NEVA_TTY_DEFAULT_INTR  0x03U
#define NEVA_TTY_DEFAULT_SUSP  0x1AU

// READ and READ_OUTPUT encode a byte as value+1. Zero is canonical EOF;
// WOULD_BLOCK means wait on DUP_STATE_EVENT and retry.
#define NEVA_TTY_BYTE_ENCODE(value) ((uint32_t)(uint8_t)(value) + 1U)
#define NEVA_TTY_BYTE_DECODE(value) ((uint8_t)((value) - 1U))

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t state;
    uint32_t flags;
    uint32_t rows;
    uint32_t columns;
    uint32_t input_bytes;
    uint32_t output_bytes;
    uint64_t terminal_id;
    uint64_t session_id;
    uint64_t foreground_group_id;
    uint64_t reserved;
} NevaTtyInfoV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t flags;
    uint8_t erase;
    uint8_t kill;
    uint8_t eof;
    uint8_t intr;
    uint8_t susp;
    uint8_t reserved0[3];
    uint64_t reserved[2];
} NevaTtyAttributesV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t process_group_handle;
    uint32_t expected_group_generation;
    uint64_t session_id;
    uint64_t reserved;
} NevaTtyForegroundV1;

static inline uint32_t neva_tty_method_mask(uint32_t method) {
    return method == 0 || method > 32 ? 0U : 1U << (method - 1U);
}

_Static_assert(sizeof(NevaTtyInfoV1) == 64,
               "NevaTtyInfoV1 layout changed");
_Static_assert(sizeof(NevaTtyAttributesV1) == 40,
               "NevaTtyAttributesV1 layout changed");
_Static_assert(sizeof(NevaTtyForegroundV1) == 32,
               "NevaTtyForegroundV1 layout changed");
