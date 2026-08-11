#pragma once

#include "status.h"

#include <stddef.h>
#include <stdint.h>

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
#define INITD_MAX_CAPABILITIES_PER_UNIT 8U
#define INITD_MAX_FS_RULES_PER_UNIT 16U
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

#define INITD_RIGHT_READ (1U << 0)
#define INITD_RIGHT_WRITE (1U << 1)
#define INITD_RIGHT_RPC (1U << 2)
#define INITD_RIGHT_TRANSFER (1U << 3)
#define INITD_FS_RIGHT_LOOKUP (1U << 8)
#define INITD_FS_RIGHT_ENUMERATE (1U << 9)
#define INITD_FS_RIGHT_READ_DATA (1U << 10)
#define INITD_FS_RIGHT_WRITE_DATA (1U << 11)
#define INITD_FS_RIGHT_CREATE (1U << 12)
#define INITD_FS_RIGHT_REMOVE (1U << 13)
#define INITD_FS_RIGHT_RENAME_LINK (1U << 14)
#define INITD_FS_RIGHT_EXECUTE_MAP (1U << 15)
#define INITD_FS_RIGHT_METADATA_READ (1U << 16)
#define INITD_FS_RIGHT_METADATA_WRITE (1U << 17)
#define INITD_FS_RIGHT_MOUNT_ADMIN (1U << 18)
#define INITD_RIGHTS_MASK \
    (INITD_RIGHT_READ | INITD_RIGHT_WRITE | INITD_RIGHT_RPC \
     | INITD_RIGHT_TRANSFER | INITD_FS_RIGHT_LOOKUP \
     | INITD_FS_RIGHT_ENUMERATE | INITD_FS_RIGHT_READ_DATA \
     | INITD_FS_RIGHT_WRITE_DATA | INITD_FS_RIGHT_CREATE \
     | INITD_FS_RIGHT_REMOVE | INITD_FS_RIGHT_RENAME_LINK \
     | INITD_FS_RIGHT_EXECUTE_MAP | INITD_FS_RIGHT_METADATA_READ \
     | INITD_FS_RIGHT_METADATA_WRITE | INITD_FS_RIGHT_MOUNT_ADMIN)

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
