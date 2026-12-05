#pragma once

#include "neva_abi.h"

#include <stdint.h>

// Logical input driver port contract (NEVAINP1).
// Hardware-neutral interface exposed by isolated input driver domains
// (e.g., drv-virtio-input) to user-space compositors such as waylandd.

#define NEVA_INPUT_SERVICE_ABI_VERSION 1U
#define NEVA_INPUT_DRIVER_INTERFACE_ID 0x4E455641494E5031ULL // "NEVAINP1"

#define NEVA_INPUT_INFO_MAGIC  0x31494E49U // "INI1"
#define NEVA_INPUT_BATCH_MAGIC 0x31424E49U // "INB1"
#define NEVA_INPUT_BATCH_MAX   32U

typedef enum {
    INPUT_DRIVER_RPC_QUERY       = 1,
    INPUT_DRIVER_RPC_DUP_EVENT   = 2,
    INPUT_DRIVER_RPC_READ_EVENTS = 3,
} InputDriverRpc;

typedef struct {
    uint64_t timestamp_ms;
    uint16_t type;
    uint16_t code;
    int32_t  value;
} NevaInputEventV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint64_t capabilities;
    uint32_t generation;
    uint32_t flags;
    char     device_name[32];
    uint64_t event_count;
} NevaInputInfoV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t count;
    uint32_t has_more;
    NevaInputEventV1 events[NEVA_INPUT_BATCH_MAX];
} NevaInputBatchV1;

_Static_assert(sizeof(NevaInputEventV1) == 16,
               "NevaInputEventV1 layout changed");
_Static_assert(sizeof(NevaInputInfoV1) == 64,
               "NevaInputInfoV1 layout changed");
_Static_assert(sizeof(NevaInputBatchV1) == 16 + 32 * 16,
               "NevaInputBatchV1 layout changed");
