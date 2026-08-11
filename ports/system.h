//
// ISystem — System object interface for Neva OS
//
// Provides system-level introspection and utility RPC methods.
//

#pragma once

#include "object.h"

// System RPC method numbers
typedef enum {
    SYSTEM_RPC_GET_CPU_ID = 1,  // returns current CPU ID
    SYSTEM_RPC_UPTIME     = 2,  // returns milliseconds since boot
    SYSTEM_RPC_PROC_LIST  = 3,  // arg0=buf, arg1=size -> count of ProcInfoEntry
    SYSTEM_RPC_MEM_INFO   = 4,  // arg0=uint64_t[4] out -> {heap_used, heap_size, pmm_free, pmm_total}
    SYSTEM_RPC_INPUT_STATS = 5, // arg0=uint64_t[8] out -> pointer-free input counters
    SYSTEM_RPC_RANDOM     = 6,  // returns prng_next()
    SYSTEM_RPC_COUNTER_FREQUENCY = 7, // returns architectural counter Hz
    SYSTEM_RPC_COUNTER_TICKS = 8, // returns system-wide monotonic counter ticks
} SystemRpc;

// Initialize the global system object
NevaObject* system_init(void);
