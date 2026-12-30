#pragma once

#include "neva_abi.h"

#include <stddef.h>
#include <stdint.h>

typedef enum {
    INIT_STATUS_OK = 0,
    INIT_STATUS_INVALID_ARGUMENT = -1,
    INIT_STATUS_BOUNDS = -2,
    INIT_STATUS_CORRUPT = -3,
    INIT_STATUS_NOT_FOUND = -4,
    INIT_STATUS_ALREADY_EXISTS = -5,
    INIT_STATUS_CYCLE = -6,
    INIT_STATUS_CONFLICT = -7,
    INIT_STATUS_BAD_STATE = -8,
    INIT_STATUS_BACKEND = -9,
    INIT_STATUS_TIMED_OUT = -10,
    INIT_STATUS_STALE = -11,
    INIT_STATUS_BUSY = -12,
    INIT_STATUS_DEPENDENCY = -13,
    INIT_STATUS_RATE_LIMITED = -14,
} InitStatus;

#define INITD_MANIFEST_MAGIC 0x314D494EU // "NIM1" in little-endian order
#define INITD_MANIFEST_VERSION 1U
#define INITD_MANIFEST_HEADER_SIZE 72U
#define INITD_MANIFEST_UNIT_SIZE 64U
#define INITD_MANIFEST_EDGE_SIZE 8U
#define INITD_MANIFEST_CAPABILITY_SIZE 24U
#define INITD_MANIFEST_FS_RULE_SIZE 32U

#define INITD_MAX_UNITS 64U
#define INITD_MAX_EDGES 512U
#define INITD_MAX_CAPABILITIES 512U
#define INITD_MAX_FS_RULES 1024U
#define INITD_MAX_DEPENDENCIES_PER_TYPE 16U
#define INITD_MAX_CAPABILITIES_PER_UNIT 12U
#define INITD_MAX_FS_RULES_PER_UNIT 32U
#define INITD_MAX_NAME 63U
#define INITD_MAX_EXEC 255U
#define INITD_MAX_ARGV 256U
#define INITD_MAX_STRING_BYTES 32768U
#define INITD_MAX_TIMEOUT_MS 86400000U

#define INITD_UNIT_FLAG_CRITICAL (1U << 0)
#define INITD_UNIT_FLAGS_MASK INITD_UNIT_FLAG_CRITICAL

#define INITD_CAPABILITY_FLAG_OPTIONAL (1U << 0)
#define INITD_CAPABILITY_FLAG_MOVE (1U << 1)
#define INITD_CAPABILITY_FLAGS_MASK \
    (INITD_CAPABILITY_FLAG_OPTIONAL | INITD_CAPABILITY_FLAG_MOVE)

#define INITD_FS_FLAG_NOFOLLOW (1U << 0)
#define INITD_FS_FLAG_BENEATH (1U << 1)
#define INITD_FS_FLAG_NO_XDEV (1U << 2)
#define INITD_FS_FLAGS_MASK \
    (INITD_FS_FLAG_NOFOLLOW | INITD_FS_FLAG_BENEATH | INITD_FS_FLAG_NO_XDEV)

#define INITD_RIGHT_READ HANDLE_RIGHT_READ
#define INITD_RIGHT_WRITE HANDLE_RIGHT_WRITE
#define INITD_RIGHT_RPC HANDLE_RIGHT_RPC
#define INITD_RIGHT_TRANSFER HANDLE_RIGHT_TRANSFER
#define INITD_FS_RIGHT_LOOKUP HANDLE_RIGHT_LOOKUP
#define INITD_FS_RIGHT_ENUMERATE HANDLE_RIGHT_ENUMERATE
#define INITD_FS_RIGHT_READ_DATA HANDLE_RIGHT_READ_DATA
#define INITD_FS_RIGHT_WRITE_DATA HANDLE_RIGHT_WRITE_DATA
#define INITD_FS_RIGHT_CREATE HANDLE_RIGHT_CREATE
#define INITD_FS_RIGHT_REMOVE HANDLE_RIGHT_REMOVE
#define INITD_FS_RIGHT_RENAME_LINK HANDLE_RIGHT_RENAME_LINK
#define INITD_FS_RIGHT_EXECUTE_MAP HANDLE_RIGHT_EXECUTE_MAP
#define INITD_FS_RIGHT_METADATA_READ HANDLE_RIGHT_METADATA_READ
#define INITD_FS_RIGHT_METADATA_WRITE HANDLE_RIGHT_METADATA_WRITE
#define INITD_FS_RIGHT_MOUNT_ADMIN HANDLE_RIGHT_MOUNT_ADMIN
#define INITD_RIGHTS_MASK HANDLE_RIGHT_KNOWN_MASK

typedef enum {
    INIT_UNIT_SERVICE = 1,
    INIT_UNIT_ENDPOINT = 2,
    INIT_UNIT_MOUNT = 3,
    INIT_UNIT_TARGET = 4,
} InitUnitKind;

typedef enum {
    INIT_SERVICE_SIMPLE = 1,
    INIT_SERVICE_NOTIFY = 2,
} InitServiceType;

typedef enum {
    INIT_RESTART_NO = 0,
    INIT_RESTART_ON_FAILURE = 1,
    INIT_RESTART_ALWAYS = 2,
} InitRestartPolicy;

typedef enum {
    INIT_CRITICAL_NONE = 0,
    INIT_CRITICAL_RESCUE = 1,
    INIT_CRITICAL_REBOOT = 2,
    INIT_CRITICAL_HALT = 3,
} InitCriticalAction;

typedef enum {
    INIT_EDGE_REQUIRES = 1,
    INIT_EDGE_WANTS = 2,
    INIT_EDGE_AFTER = 3,
    INIT_EDGE_BEFORE = 4,
    INIT_EDGE_CONFLICTS = 5,
    INIT_EDGE_BINDS_TO = 6,
    INIT_EDGE_PART_OF = 7,
    INIT_EDGE_ON_FAILURE = 8,
} InitEdgeType;

typedef enum {
    INIT_CAPABILITY_REQUIRE = 1,
    INIT_CAPABILITY_PROVIDE = 2,
    INIT_CAPABILITY_CREDENTIAL = 3,
} InitCapabilityKind;

typedef enum {
    INIT_FS_READ_ONLY = 1,
    INIT_FS_READ_WRITE = 2,
    INIT_FS_STATE_DIRECTORY = 3,
    INIT_FS_RUNTIME_DIRECTORY = 4,
    INIT_FS_PREOPEN = 5,
    INIT_FS_DEVICE = 6,
    INIT_FS_PROC = 7,
    INIT_FS_READ_ONLY_NOEXEC = 8,
    INIT_FS_DIRECTORY = 9,
} InitFsRuleKind;

typedef enum {
    INIT_ROOT_EMPTY = 0,
    INIT_ROOT_SYSTEM_RO = 1,
    INIT_ROOT_NAMED = 2,
} InitRootMode;

typedef struct {
    uint32_t offset;
    uint16_t length;
} InitStringRef;

typedef struct {
    InitStringRef name;
    InitStringRef executable;
    InitStringRef argv;
    InitUnitKind kind;
    InitServiceType service_type;
    InitRestartPolicy restart;
    InitCriticalAction critical_action;
    uint16_t flags;
    uint32_t start_timeout_ms;
    uint32_t stop_timeout_ms;
    uint32_t watchdog_ms;
    uint32_t restart_delay_ms;
    uint32_t restart_backoff_max_ms;
    uint32_t start_limit_interval_ms;
    uint32_t stable_ready_ms;
    uint16_t start_limit_burst;
    InitRootMode root_mode;
    uint8_t private_tmp;
    InitStringRef root_name;
} InitUnit;

typedef struct {
    uint16_t source;
    uint16_t target;
    InitEdgeType type;
} InitEdge;

typedef struct {
    uint16_t unit;
    InitCapabilityKind kind;
    uint8_t flags;
    InitStringRef name;
    InitStringRef provider;
    uint32_t rights;
} InitCapability;

typedef struct {
    uint16_t unit;
    InitFsRuleKind kind;
    uint8_t flags;
    InitStringRef source;
    InitStringRef target;
    uint64_t quota_bytes;
    uint32_t rights;
} InitFsRule;

typedef struct {
    const uint8_t* blob;
    size_t blob_size;
    const uint8_t* strings;
    uint32_t string_bytes;
    uint16_t unit_count;
    uint16_t edge_count;
    uint16_t capability_count;
    uint16_t fs_rule_count;
    InitUnit units[INITD_MAX_UNITS];
    InitEdge edges[INITD_MAX_EDGES];
    InitCapability capabilities[INITD_MAX_CAPABILITIES];
    InitFsRule fs_rules[INITD_MAX_FS_RULES];
} InitManifest;

InitStatus init_manifest_parse(const void* data, size_t size,
                               InitManifest* manifest);
uint32_t init_manifest_crc32(const void* data, size_t size);
const char* init_manifest_string(const InitManifest* manifest,
                                 InitStringRef reference);
int init_manifest_string_equals(const InitManifest* manifest,
                                InitStringRef reference, const char* text);
int init_manifest_find_unit(const InitManifest* manifest, const char* name);
