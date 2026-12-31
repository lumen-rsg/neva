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
    SYSTEM_RPC_CPU_STATS = 14,  // arg0=NevaCpuStatsV1*, arg1=size -> 0 on success
    SYSTEM_RPC_PROC_LIST_EX = 15, // arg0=NevaProcInfoExV1*, arg1=size -> count
    SYSTEM_RPC_SET_COMM = 16,   // arg0=const char*, arg1=len (1..15) -> 0 on success
    SYSTEM_RPC_COUNTER_EPOCH = 17, // returns architectural counter boot epoch ticks
    SYSTEM_RPC_POWEROFF = 18,   // arg0=0 -> PSCI SYSTEM_OFF (requires HANDLE_RIGHT_ADMIN)
    SYSTEM_RPC_REBOOT = 19,     // arg0=0 -> PSCI SYSTEM_RESET (requires HANDLE_RIGHT_ADMIN)
    SYSTEM_RPC_PROC_INFO_SINGLE = 20, // arg0=NevaProcInfoSingleV1*, arg1=size, arg2=pid (0=self)
} SystemRpc;

#define NEVA_CPU_STATS_MAGIC 0x3153434EU // "NCS1"
#define NEVA_CPU_STATS_VERSION 1U

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t cpu_count;
    uint32_t procs_running;
    uint32_t procs_blocked;
    uint32_t procs_total;
    uint64_t total_busy_ns;
    uint64_t total_idle_ns;
    uint64_t context_switches;
    uint64_t total_forks;
    uint64_t per_cpu_busy_ns[8];
    uint64_t per_cpu_idle_ns[8];
} NevaCpuStatsV1;

_Static_assert(sizeof(NevaCpuStatsV1) == 184, "NevaCpuStatsV1 layout changed");

typedef struct {
    uint32_t pid;
    uint32_t tgid;
    uint32_t parent_pid;
    uint32_t uid;
    uint32_t gid;
    uint32_t state;
    uint64_t rss_pages;
    uint64_t vsize_pages;
    uint64_t cpu_time_ns;
    uint64_t start_time_ns;
    char comm[16];
} NevaProcInfoExV1;

_Static_assert(sizeof(NevaProcInfoExV1) == 72, "NevaProcInfoExV1 layout changed");

#define NEVA_PROC_INFO_SINGLE_MAGIC 0x3150534EU // "NSP1"
#define NEVA_PROC_INFO_SINGLE_VERSION 1U

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t pid;
    uint32_t tgid;
    uint32_t parent_pid;
    uint32_t state;
    uint32_t uid;
    uint32_t gid;
    uint32_t euid;
    uint32_t egid;
    uint64_t start_time_ns;
} NevaProcInfoSingleV1;

_Static_assert(sizeof(NevaProcInfoSingleV1) == 48,
               "NevaProcInfoSingleV1 layout changed");

void scheduler_get_cpu_stats(NevaCpuStatsV1* out);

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

// Configure the platform poweroff/reset conduit discovered during boot
void system_set_reset_method(uint32_t reset_method);

// Initialize the global system object
NevaObject* system_init(void);
