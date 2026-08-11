#pragma once

#include "neva_abi.h"

#include <stdint.h>

#define NEVA_NAMED_INTERFACE_ID 0x4E4556414E414D31ULL // "NEVANAM1"
#define NEVA_ACTIVATION_INTERFACE_BASE 0x4E45564141435400ULL // "NEVAACT\0"

#define NEVA_NAMED_MAX_ENTRIES 16U
#define NEVA_NAMED_NAME_MAX 31U

typedef enum {
    NAMED_RPC_LOOKUP = 1,
    NAMED_RPC_COUNT = 2,
} NamedRpc;

typedef enum {
    SERVICE_ACTIVATION_RPC_RESOLVE = 1,
} ServiceActivationRpc;

typedef enum {
    NEVA_NAMED_VIEW_PUBLIC = 1,
    NEVA_NAMED_VIEW_SYSTEM = 2,
    NEVA_NAMED_VIEW_ADMIN = 3,
} NevaNamedView;

static inline uint32_t neva_named_method_mask(uint32_t method) {
    return method == 0 || method > 32U ? 0U : 1U << (method - 1U);
}
