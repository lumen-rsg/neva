#pragma once

#include "neva_abi.h"

#include <stddef.h>
#include <stdint.h>

// Item B capability-native process and service ABI. Published values are
// append-only within version 1; implementation state is documented separately.

#define NEVA_SERVICE_ABI_VERSION 1U

#define NEVA_SPAWN_SPEC_MAGIC 0x3150534EU // "NSP1"
#define NEVA_STARTUP_INFO_MAGIC 0x3154534EU // "NST1"
#define NEVA_DOMAIN_LIMITS_MAGIC 0x314D444EU // "NDM1"
#define NEVA_PROCESS_INFO_MAGIC 0x3143504EU // "NPC1"
#define NEVA_DOMAIN_INFO_MAGIC 0x3149444EU // "NDI1"
#define NEVA_SERVICE_PORT_MAGIC 0x3154504EU // "NPT1"
#define NEVA_SERVICE_BIND_MAGIC 0x3142504EU // "NPB1"
#define NEVA_REMOTE_MINT_MAGIC 0x314D524EU // "NRM1"
#define NEVA_EXECUTABLE_SNAPSHOT_MAGIC 0x3158454EU // "NEX1"
#define NEVA_REMOTE_INFO_MAGIC 0x3149524EU // "NRI1"
#define NEVA_BINDING_INFO_MAGIC 0x3149424EU // "NBI1"
#define NEVA_BOOT_INFO_MAGIC 0x3155424EU // "NBU1"
#define NEVA_USER_FACTORY_MAGIC 0x3146554EU // "NUF1"

#define NEVA_USER_CATALOG_INTERFACE_BASE 0x4E45565543000000ULL // "NEVUC\0\0\0"
#define NEVA_AUTH_INTERFACE_ID 0x4E45564141555448ULL // "NEVAAUTH"
#define NEVA_SESSION_AUTOLOGIN_OBJECT_ID 1ULL

#define NEVA_SPAWN_SPEC_MAX_BYTES 4096U
#define NEVA_SPAWN_MAX_ARGUMENTS 32U
#define NEVA_SPAWN_MAX_ARGUMENT_BYTES 1024U
#define NEVA_SPAWN_MAX_HANDLES 16U
#define NEVA_BOOTSTRAP_NAME_MAX 31U
#define NEVA_STARTUP_MAX_HANDLES 16U
#define NEVA_STARTUP_MAX_STRING_BYTES 512U

#define NEVA_DOMAIN_MAX_PROCESSES 512U
#define NEVA_DOMAIN_MAX_HANDLES 16384U

#define NEVA_SERVICE_QUEUE_MAX 8U
#define NEVA_SERVICE_INFLIGHT_MAX 32U
#define NEVA_SERVICE_CALLS_PER_PROCESS_MAX 4U
#define NEVA_SERVICE_PAYLOAD_MAX 4096U
#define NEVA_SERVICE_PORT_PAYLOAD_MAX (32U * 1024U)
#define NEVA_SERVICE_GLOBAL_PAYLOAD_MAX (256U * 1024U)
#define NEVA_BOOT_ARTIFACT_MAX 64U

typedef enum {
    PROCESS_FACTORY_RPC_CREATE_DOMAIN = 1,
    PROCESS_FACTORY_RPC_SPAWN = 2,
    PROCESS_FACTORY_RPC_CREATE_SERVICE_PORT = 3,
    PROCESS_FACTORY_RPC_DERIVE_USER = 4,
    PROCESS_FACTORY_RPC_CREATE_JOB_CONTROL = 5,
} ProcessFactoryRpc;

typedef enum {
    PROCESS_RPC_QUERY = 1,
    PROCESS_RPC_SIGNAL = 2,
    PROCESS_RPC_TERMINATE = 3,
    PROCESS_RPC_DUP_EXIT_EVENT = 4,
    PROCESS_RPC_RESUME = 5,
    PROCESS_RPC_QUERY_JOB_CONTROL = 6,
    PROCESS_RPC_DUP_STATE_EVENT = 7,
    // GETSID/GETPGID arg0 optionally names a credential-checked PID through self.
    // DUP_GROUP arg0 optionally selects a group in self's current session.
    PROCESS_RPC_GETSID = 8,
    PROCESS_RPC_SETSID = 9,
    PROCESS_RPC_GETPGID = 10,
    PROCESS_RPC_SETPGID = 11,
    PROCESS_RPC_DUP_GROUP = 12,
} ProcessRpc;

typedef enum {
    SERVICE_DOMAIN_RPC_QUERY = 1,
    SERVICE_DOMAIN_RPC_TERMINATE = 2,
    SERVICE_DOMAIN_RPC_DUP_EMPTY_EVENT = 3,
} ServiceDomainRpc;

typedef enum {
    SERVICE_PORT_RPC_MINT_REMOTE = 1,
    SERVICE_PORT_RPC_BIND = 2,
    SERVICE_PORT_RPC_QUERY = 3,
    SERVICE_PORT_RPC_MINT_REMOTE_V2 = 4,
    SERVICE_PORT_RPC_RESERVED_EXECUTABLE_SNAPSHOT = 5,
    // Provider-only lifetime query: arg0 object identity, arg1 object type.
    SERVICE_PORT_RPC_COUNT_REMOTE = 6,
    // Provider-only ownership check: arg0 remote handle, arg1/arg2 optional InfoV2.
    SERVICE_PORT_RPC_VERIFY_REMOTE = 7,
} ServicePortRpc;

typedef enum {
    REMOTE_OBJECT_RPC_QUERY = 1,
    REMOTE_OBJECT_RPC_GET_OPEN_FLAGS = 2,
    REMOTE_OBJECT_RPC_SET_OPEN_FLAGS = 3,
} RemoteObjectRpc;

#define NEVA_REMOTE_OPEN_NONBLOCK 1U

typedef enum {
    SERVICE_BINDING_RPC_UNBIND = 1,
    SERVICE_BINDING_RPC_QUERY = 2,
    SERVICE_BINDING_RPC_REGISTER_PEER_EVENT = 3,
} ServiceBindingRpc;

typedef enum {
    BOOT_BUNDLE_RPC_OPEN_EXECUTABLE = 1,
    BOOT_BUNDLE_RPC_OPEN_MANIFEST = 2,
    BOOT_BUNDLE_RPC_LIST = 3,
    BOOT_BUNDLE_RPC_VERIFY = 4,
    BOOT_BUNDLE_RPC_OPEN_DATA = 5,
} BootBundleRpc;

typedef enum {
    NEVA_SPAWN_TRANSFER_COPY = 1,
    NEVA_SPAWN_TRANSFER_MOVE = 2,
} NevaSpawnTransfer;

typedef enum {
    NEVA_PROCESS_CREATED = 1,
    NEVA_PROCESS_SUSPENDED = 2,
    NEVA_PROCESS_RUNNING = 3,
    NEVA_PROCESS_TERMINATING = 4,
    NEVA_PROCESS_EXITED = 5,
    NEVA_PROCESS_STOPPED = 6,
} NevaProcessState;

typedef enum {
    NEVA_DOMAIN_OPEN = 1,
    NEVA_DOMAIN_TERMINATING = 2,
    NEVA_DOMAIN_EMPTY = 3,
} NevaDomainState;

typedef enum {
    NEVA_SERVICE_BINDING_CURRENT = 1,
    NEVA_SERVICE_BINDING_RETIRED = 2,
} NevaServiceBindingState;

typedef enum {
    NEVA_BOOT_ARTIFACT_EXECUTABLE = 1,
    NEVA_BOOT_ARTIFACT_MANIFEST = 2,
    NEVA_BOOT_ARTIFACT_DATA = 3,
} NevaBootArtifactKind;

#define NEVA_SPAWN_FLAG_START_SUSPENDED (1U << 0)
#define NEVA_SPAWN_FLAGS_MASK NEVA_SPAWN_FLAG_START_SUSPENDED

#define NEVA_STARTUP_FLAG_BOOTSTRAP (1U << 0)
#define NEVA_STARTUP_FLAGS_MASK NEVA_STARTUP_FLAG_BOOTSTRAP

#define NEVA_DOMAIN_FLAG_CRITICAL (1U << 0)
#define NEVA_DOMAIN_FLAGS_MASK NEVA_DOMAIN_FLAG_CRITICAL

#define NEVA_SERVICE_PORT_FLAG_ACTIVATABLE (1U << 0)
#define NEVA_SERVICE_PORT_FLAGS_MASK NEVA_SERVICE_PORT_FLAG_ACTIVATABLE

#define NEVA_REMOTE_FLAG_ALLOW_ASYNC (1U << 0)
#define NEVA_REMOTE_FLAGS_MASK NEVA_REMOTE_FLAG_ALLOW_ASYNC

#define NEVA_BOOT_INFO_FLAG_EXTERNAL (1U << 0)
#define NEVA_BOOT_INFO_FLAGS_MASK NEVA_BOOT_INFO_FLAG_EXTERNAL

// SYS_SERVICE_RECV metadata register x[12] bit packing (append-only v1):
//   bits [15:0]  caller_egid (uint16_t)
//   bits [31:16] caller_euid (uint16_t)
//   bits [63:32] caller_tgid (uint32_t; 0 on legacy kernels -> caller_pid)
#define NEVA_SERVICE_META_EGID_MASK  0xFFFFU
#define NEVA_SERVICE_META_EUID_SHIFT 16U
#define NEVA_SERVICE_META_TGID_SHIFT 32U

static inline uint32_t neva_service_meta_caller_tgid(uint64_t meta,
                                                     uint32_t caller_pid) {
    uint32_t tgid = (uint32_t)(meta >> NEVA_SERVICE_META_TGID_SHIFT);
    return tgid != 0U ? tgid : caller_pid;
}

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t header_size;
    uint32_t total_size;
    uint32_t flags;
    uint32_t executable_handle;
    uint32_t domain_handle;
    uint32_t arguments_offset;
    uint32_t arguments_length;
    uint32_t bindings_offset;
    uint32_t names_offset;
    uint32_t names_length;
    uint16_t binding_count;
    uint16_t argument_count;
    uint32_t unit_id;
    uint32_t instance_generation;
    uint64_t reserved;
} NevaSpawnSpecV1;

typedef struct {
    uint32_t source_handle;
    uint32_t requested_rights;
    uint32_t handle_flags;
    uint8_t transfer;
    uint8_t reserved0;
    uint16_t name_length;
    uint32_t name_offset;
    uint32_t reserved1;
} NevaSpawnHandleV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t header_size;
    uint32_t total_size;
    uint32_t generation;
    uint32_t process_id;
    uint32_t domain_id;
    uint32_t handles_offset;
    uint32_t strings_offset;
    uint16_t handle_count;
    uint16_t string_bytes;
    uint32_t flags;
    uint64_t boot_nonce;
    uint32_t unit_id;
    uint32_t instance_generation;
    uint64_t reserved;
} NevaStartupInfoV1;

typedef struct {
    uint32_t handle;
    uint32_t rights;
    uint32_t flags;
    uint16_t name_offset;
    uint16_t name_length;
    uint32_t object_type;
    uint32_t reserved;
} NevaStartupHandleV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t flags;
    uint32_t max_processes;
    uint32_t max_handles;
    uint32_t reserved;
    uint64_t max_reserved_pages;
    uint64_t max_committed_private_pages;
    uint64_t max_resident_pages;
    uint64_t max_shared_mapped_pages;
    uint64_t max_pinned_pages;
} NevaDomainLimitsV1;

// Initd derives this factory before starting a user manager. The resulting
// capability binds on first use to one non-root PID/UID and may create only
// the bounded domains and catalog ports described by this record.
typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t flags;
    uint16_t max_domains;
    uint16_t max_ports;
    uint32_t reserved;
    NevaDomainLimitsV1 domain_ceiling;
} NevaUserFactoryCreateV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t process_id;
    uint32_t parent_process_id;
    uint32_t domain_id;
    uint32_t state;
    uint32_t generation;
    int32_t exit_status;
    uint32_t flags;
    uint16_t uid;
    uint16_t gid;
    uint16_t euid;
    uint16_t egid;
    uint32_t reserved0;
    uint64_t reserved[2];
} NevaProcessInfoV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t domain_id;
    uint32_t flags;
    uint32_t generation;
    uint32_t state;
    uint32_t process_count;
    uint32_t max_processes;
    uint64_t reserved_pages;
    uint64_t committed_private_pages;
    uint64_t resident_pages;
    uint64_t pinned_pages;
} NevaDomainInfoV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t flags;
    uint32_t activation_event_handle;
    uint16_t queue_limit;
    uint16_t inflight_limit;
    uint32_t reserved;
    uint64_t interface_id;
} NevaServicePortCreateV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t flags;
    uint32_t expected_generation;
    uint32_t domain_handle;
    uint32_t receive_event_handle;
    uint32_t reserved[2];
} NevaServicePortBindV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t rights;
    uint32_t flags;
    uint64_t interface_id;
    uint64_t reserved;
} NevaRemoteMintV1;

// V2 is an append-only mint operation for provider-owned child objects. The
// kernel authenticates both fields into every delivered invocation; object_id
// is opaque to the kernel and never grants access on its own.
typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t rights;
    uint32_t flags;
    uint32_t object_type;
    uint32_t reserved0;
    uint64_t interface_id;
    uint64_t object_id;
    uint64_t reserved1;
} NevaRemoteMintV2;

// Retained only to freeze the removed eager-snapshot ABI layout. Method 5 is
// reserved and providers must use PagerFile VMOs for ordinary execution.
typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t flags;
    uint32_t reserved0;
    uint64_t data_address;
    uint64_t byte_size;
    uint64_t volume_id;
    uint64_t object_id;
    uint32_t object_generation;
    uint32_t reserved1;
} NevaExecutableSnapshotV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t generation;
    uint32_t flags;
    uint16_t queued_calls;
    uint16_t inflight_calls;
    uint32_t queue_limit;
    uint32_t inflight_limit;
    uint32_t reserved;
} NevaServicePortInfoV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t generation;
    uint32_t rights;
    uint32_t flags;
    uint32_t reserved;
    uint64_t interface_id;
} NevaRemoteObjectInfoV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t generation;
    uint32_t rights;
    uint32_t flags;
    uint32_t object_type;
    uint64_t interface_id;
    uint64_t object_id;
    uint64_t port_id;
} NevaRemoteObjectInfoV2;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t generation;
    uint32_t state;
    uint32_t domain_id;
    uint16_t inflight_calls;
    uint16_t reserved0;
    uint32_t reserved1[2];
} NevaServiceBindingInfoV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t flags;
    uint32_t artifact_count;
    uint64_t bundle_id;
    uint8_t sha256[32];
    uint64_t rollback_index;
} NevaBootBundleInfoV1;

typedef struct {
    char name[32];
    uint8_t sha256[32];
    uint64_t byte_size;
    uint32_t kind;
    uint32_t flags;
} NevaBootArtifactV1;

_Static_assert(sizeof(NevaSpawnSpecV1) == 64,
               "NevaSpawnSpecV1 layout changed");
_Static_assert(offsetof(NevaSpawnSpecV1, binding_count) == 44,
               "NevaSpawnSpecV1 offsets changed");
_Static_assert(sizeof(NevaSpawnHandleV1) == 24,
               "NevaSpawnHandleV1 layout changed");
_Static_assert(sizeof(NevaStartupInfoV1) == 64,
               "NevaStartupInfoV1 layout changed");
_Static_assert(sizeof(NevaStartupHandleV1) == 24,
               "NevaStartupHandleV1 layout changed");
_Static_assert(sizeof(NevaDomainLimitsV1) == 64,
               "NevaDomainLimitsV1 layout changed");
_Static_assert(sizeof(NevaUserFactoryCreateV1) == 88,
               "NevaUserFactoryCreateV1 layout changed");
_Static_assert(sizeof(NevaProcessInfoV1) == 64,
               "NevaProcessInfoV1 layout changed");
_Static_assert(sizeof(NevaDomainInfoV1) == 64,
               "NevaDomainInfoV1 layout changed");
_Static_assert(sizeof(NevaServicePortCreateV1) == 32,
               "NevaServicePortCreateV1 layout changed");
_Static_assert(sizeof(NevaServicePortBindV1) == 32,
               "NevaServicePortBindV1 layout changed");
_Static_assert(sizeof(NevaRemoteMintV1) == 32,
               "NevaRemoteMintV1 layout changed");
_Static_assert(sizeof(NevaRemoteMintV2) == 48,
               "NevaRemoteMintV2 layout changed");
_Static_assert(sizeof(NevaExecutableSnapshotV1) == 56,
               "NevaExecutableSnapshotV1 layout changed");
_Static_assert(sizeof(NevaServicePortInfoV1) == 32,
               "NevaServicePortInfoV1 layout changed");
_Static_assert(sizeof(NevaRemoteObjectInfoV1) == 32,
               "NevaRemoteObjectInfoV1 layout changed");
_Static_assert(sizeof(NevaRemoteObjectInfoV2) == 48,
               "NevaRemoteObjectInfoV2 layout changed");
_Static_assert(sizeof(NevaServiceBindingInfoV1) == 32,
               "NevaServiceBindingInfoV1 layout changed");
_Static_assert(sizeof(NevaBootBundleInfoV1) == 64,
               "NevaBootBundleInfoV1 layout changed");
_Static_assert(sizeof(NevaBootArtifactV1) == 80,
               "NevaBootArtifactV1 layout changed");
