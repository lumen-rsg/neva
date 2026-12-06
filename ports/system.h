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
    SYSTEM_RPC_ITEM_C_DIAGNOSTICS = 9, // arg0=NevaItemCDiagnosticsV1*, arg1=size
    SYSTEM_RPC_ENTROPY = 10, // arg0=buf, arg1=len (0..256), arg2=flags (0)
    SYSTEM_RPC_ENTROPY_STATUS = 11, // returns NEVA_ENTROPY_STATUS_* bitmask
    SYSTEM_RPC_REALTIME_NS = 12, // returns Unix epoch nanoseconds or 0 if unset
    SYSTEM_RPC_RTC_STATUS = 13, // returns NEVA_RTC_STATUS_* bitmask
} SystemRpc;

#define NEVA_SYSTEM_ENTROPY_MAX 256U
#ifndef NEVA_ENTROPY_STATUS_READY
#define NEVA_ENTROPY_STATUS_READY  (1U << 0)
#define NEVA_ENTROPY_STATUS_HW_RNG (1U << 1)
#endif

#ifndef NEVA_RTC_STATUS_READY
#define NEVA_RTC_STATUS_READY  (1U << 0)
#define NEVA_RTC_STATUS_HW_RTC (1U << 1)
#endif

#define NEVA_ITEM_C_DIAGNOSTICS_MAGIC 0x3144434EU // "NCD1"
#define NEVA_ITEM_C_DIAGNOSTICS_VERSION 1U

// Pointer-free, monotonic Item C observability plus the two live VM gauges.
// Values intentionally expose no kernel or physical address.
typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t flags;
    uint32_t reserved;
    uint64_t minor_faults;
    uint64_t cow_faults;
    uint64_t pager_faults;
    uint64_t resident_pages;
    uint64_t committed_private_pages;
    uint64_t quota_rejects;
    uint64_t pager_cache_hits;
    uint64_t pager_cache_misses;
    uint64_t pager_cache_evictions;
    uint64_t pager_writebacks_started;
    uint64_t pager_writebacks_completed;
    uint64_t pager_writebacks_failed;
    uint64_t event_wake_signaled;
    uint64_t event_wake_completed;
    uint64_t event_wake_timed_out;
    uint64_t event_wake_interrupted;
    uint64_t event_wake_revoked;
} NevaItemCDiagnosticsV1;

_Static_assert(sizeof(NevaItemCDiagnosticsV1) == 152,
               "NevaItemCDiagnosticsV1 layout changed");

// Initialize the global system object
NevaObject* system_init(void);
