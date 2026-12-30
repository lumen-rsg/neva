#pragma once

#include <stdint.h>

#include "neva_abi.h"

#define NEVA_PAGER_ABI_VERSION 1U

#define NEVA_VM_OBJECT_INFO_MAGIC 0x314F4D56U // "VMO1"
#define NEVA_PAGER_INFO_MAGIC     0x31524750U // "PGR1"
#define NEVA_PAGER_STATS_MAGIC    0x31545350U // "PST1"
#define NEVA_FRAME_GRANT_MAGIC    0x314D5246U // "FRM1"
#define NEVA_PAGER_FAULT_MAGIC    0x31544650U // "PFT1"
#define NEVA_PAGER_VMO_CREATE_MAGIC 0x31434D56U // "VMC1"
#define NEVA_VM_OBJECT_PREFILL_MAGIC 0x31504D56U // "VMP1"
#define NEVA_PAGER_INTERFACE_ID 0x4E45564150414745ULL // "NEVAPAGE"

#define NEVA_VMO_MAX_SIZE (1ULL << 34)
#define NEVA_PAGER_MAX_CACHE_PAGES 262144ULL
#define NEVA_VM_OBJECT_PREFILL_MAX_PAGES 16U

typedef enum {
    VM_OBJECT_RPC_QUERY = 1,
    VM_OBJECT_RPC_RESIZE = 2,
    VM_OBJECT_RPC_PREFILL = 3,
    VM_OBJECT_RPC_SEAL = 4,
    VM_OBJECT_RPC_REVOKE = 5,
} VmObjectRpc;

typedef enum {
    VM_OBJECT_SEAL_SEAL   = 1U << 0,
    VM_OBJECT_SEAL_SHRINK = 1U << 1,
    VM_OBJECT_SEAL_GROW   = 1U << 2,
    VM_OBJECT_SEAL_WRITE  = 1U << 3,
} VmObjectSealFlags;

#define VM_OBJECT_SEAL_MASK (VM_OBJECT_SEAL_SEAL \
                             | VM_OBJECT_SEAL_SHRINK \
                             | VM_OBJECT_SEAL_GROW \
                             | VM_OBJECT_SEAL_WRITE)

typedef enum {
    PAGER_RPC_QUERY = 1,
    PAGER_RPC_QUERY_STATS = 2,
} PagerRpc;

typedef enum {
    FRAME_GRANT_RPC_QUERY = 1,
    FRAME_GRANT_RPC_MAP = 2,
    FRAME_GRANT_RPC_UNMAP = 3,
} FrameGrantRpc;

typedef enum {
    FRAME_GRANT_FLAG_READ_ONLY = 1U << 0,
} FrameGrantFlags;

#define FRAME_GRANT_FLAGS_MASK FRAME_GRANT_FLAG_READ_ONLY

typedef enum {
    PAGER_REQUEST_PAGE_IN = 1,
    PAGER_REQUEST_DIRTY = 2,
    PAGER_REQUEST_WRITEBACK = 3,
} PagerRequest;

typedef enum {
    PAGER_ACCESS_READ = 1,
    PAGER_ACCESS_WRITE = 2,
    PAGER_ACCESS_EXECUTE = 3,
} PagerAccess;

typedef enum {
    VM_OBJECT_FLAG_ANONYMOUS = 1U << 0,
    VM_OBJECT_FLAG_PAGER_BACKED = 1U << 1,
    VM_OBJECT_FLAG_RESIZABLE = 1U << 2,
    VM_OBJECT_FLAG_EXECUTABLE = 1U << 3,
    VM_OBJECT_FLAG_DEVICE_APERTURE = 1U << 4,
    // Read-only status bits reported in NevaVmObjectInfoV1.flags (never set at create)
    VM_OBJECT_FLAG_SEAL_SEAL = 1U << 8,
    VM_OBJECT_FLAG_SEAL_SHRINK = 1U << 9,
    VM_OBJECT_FLAG_SEAL_GROW = 1U << 10,
    VM_OBJECT_FLAG_SEAL_WRITE = 1U << 11,
    VM_OBJECT_FLAG_REVOKED = 1U << 12,
} VmObjectFlags;

#define VM_OBJECT_FLAGS_MASK (VM_OBJECT_FLAG_ANONYMOUS \
                              | VM_OBJECT_FLAG_PAGER_BACKED \
                              | VM_OBJECT_FLAG_RESIZABLE \
                              | VM_OBJECT_FLAG_EXECUTABLE \
                              | VM_OBJECT_FLAG_DEVICE_APERTURE)

typedef enum {
    PAGER_INVALIDATE_DISCARD_CLEAN = 1U << 0,
    PAGER_INVALIDATE_TRUNCATE = 1U << 1,
} PagerInvalidateFlags;

#define PAGER_INVALIDATE_FLAGS_MASK (PAGER_INVALIDATE_DISCARD_CLEAN \
                                     | PAGER_INVALIDATE_TRUNCATE)

typedef enum {
    NEVA_MSYNC_ASYNC = 1U << 0,
    NEVA_MSYNC_INVALIDATE = 1U << 1,
} NevaMsyncFlags;

#define NEVA_MSYNC_FLAGS_MASK (NEVA_MSYNC_ASYNC | NEVA_MSYNC_INVALIDATE)
#define NEVA_MSYNC_MAX_PAGES 8U

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t flags;
    uint32_t max_prot;
    uint64_t object_id;
    uint64_t generation;
    uint64_t size_bytes;
    uint64_t resident_pages;
    uint64_t pager_id;
    uint64_t dirty_pages;
} NevaVmObjectInfoV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t flags;
    uint32_t reserved0;
    uint64_t pager_id;
    uint64_t generation;
    uint64_t cache_limit_pages;
    uint64_t resident_pages;
    uint64_t in_flight_requests;
} NevaPagerInfoV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t flags;
    uint32_t reserved0;
    uint64_t pager_id;
    uint64_t generation;
    uint64_t cache_hits;
    uint64_t cache_misses;
    uint64_t cache_evictions;
    uint64_t recursion_rejects;
} NevaPagerStatsV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t flags;
    uint32_t reserved0;
    uint64_t frame_id;
    uint64_t fault_cookie;
    uint64_t object_id;
    uint64_t page_index;
    uint64_t reserved1;
} NevaFrameGrantInfoV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t flags;
    uint32_t max_prot;
    uint64_t stable_filesystem_id;
    uint64_t stable_object_id;
    uint64_t object_generation;
    uint64_t size_bytes;
    uint64_t pager_offset;
    uint64_t expected_pager_generation;
    uint64_t reserved0;
    uint64_t reserved1;
} NevaPagerVmObjectCreateV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t pager_handle;
    uint32_t flags;
    uint64_t expected_generation;
    uint64_t start_page_index;
    uint64_t user_buffer;
    uint64_t byte_length;
} NevaVmObjectPrefillV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t request;
    uint32_t access;
    uint64_t fault_cookie;
    uint64_t pager_id;
    uint64_t pager_generation;
    uint64_t object_id;
    uint64_t object_generation;
    uint64_t page_index;
    uint64_t frame_handle;
    uint64_t reserved0;
} NevaPagerFaultV1;

_Static_assert(sizeof(NevaVmObjectInfoV1) == 64,
               "NevaVmObjectInfoV1 layout changed");
_Static_assert(sizeof(NevaPagerInfoV1) == 56,
               "NevaPagerInfoV1 layout changed");
_Static_assert(sizeof(NevaPagerStatsV1) == 64,
               "NevaPagerStatsV1 layout changed");
_Static_assert(sizeof(NevaFrameGrantInfoV1) == 56,
               "NevaFrameGrantInfoV1 layout changed");
_Static_assert(sizeof(NevaPagerVmObjectCreateV1) == 80,
               "NevaPagerVmObjectCreateV1 layout changed");
_Static_assert(sizeof(NevaVmObjectPrefillV1) == 48,
               "NevaVmObjectPrefillV1 layout changed");
_Static_assert(sizeof(NevaPagerFaultV1) == 80,
               "NevaPagerFaultV1 layout changed");
