#pragma once

#include "neva_abi.h"

#include <stddef.h>
#include <stdint.h>

// Item B capability-rooted filesystem and pager-entry ABI. Control messages
// are bounded and carry handles or immutable identities, never server pointers.

#define NEVA_FILESYSTEM_ABI_VERSION 1U

#define NEVA_NAMESPACE_INTERFACE_ID 0x4E4556414E535031ULL // "NEVANSP1"
#define NEVA_DIRECTORY_INTERFACE_ID 0x4E45564144495231ULL // "NEVADIR1"
#define NEVA_FILE_INTERFACE_ID 0x4E45564146494C31ULL // "NEVAFIL1"
#define NEVA_FILE_DESCRIPTION_INTERFACE_ID 0x4E45564146445331ULL // "NEVAFDS1"
#define NEVA_MOUNT_PROVIDER_INTERFACE_ID 0x4E4556414D4E5431ULL // "NEVAMNT1"
#define NEVA_PAGER_FILE_INTERFACE_ID 0x4E45564150475231ULL // "NEVAPGR1"

// Initd assigns one stateless immutable empty view identity per supervised unit.
// Vfsd can reconstruct these views after a restart without retaining policy state.
#define NEVA_NAMESPACE_EMPTY_VIEW_BASE 0x100000000ULL
#define NEVA_NAMESPACE_EMPTY_VIEW_COUNT 64ULL

// System-read-only views are also stateless and unit-specific. They expose the
// system provider through an immutable view without writable or mount authority.
#define NEVA_NAMESPACE_SYSTEM_RO_VIEW_BASE 0x100000100ULL
#define NEVA_NAMESPACE_SYSTEM_RO_VIEW_COUNT 64ULL

// Account views are derived only from the exact read-only /etc manifest rule.
// They expose the account directory without the surrounding system root.
#define NEVA_NAMESPACE_ACCOUNT_RO_VIEW_BASE 0x100000200ULL
#define NEVA_NAMESPACE_ACCOUNT_RO_VIEW_COUNT 64ULL

// Production per-unit views derive their complete policy from manifest.base.
#define NEVA_NAMESPACE_UNIT_VIEW_BASE 0x100000300ULL
#define NEVA_NAMESPACE_UNIT_VIEW_COUNT 64ULL

#define NEVA_NAMESPACE_INFO_MAGIC 0x314E534EU // "NSN1"
#define NEVA_RESOLVE_MAGIC 0x3152534EU // "NSR1"
#define NEVA_MUTATION_MAGIC 0x314D534EU // "NSM1"
#define NEVA_RENAME_MAGIC 0x3158524EU // "NRX1"
#define NEVA_DIRECTORY_INFO_MAGIC 0x3149444EU // "NDI1"
#define NEVA_DIRECTORY_ENUM_MAGIC 0x3145444EU // "NDE1"
#define NEVA_FILE_INFO_MAGIC 0x3149464EU // "NFI1"
#define NEVA_FILE_IO_MAGIC 0x314F494EU // "NIO1"
#define NEVA_FILE_RESIZE_MAGIC 0x315A464EU // "NFZ1"
#define NEVA_FILE_METADATA_MAGIC 0x314D464EU // "NFM1"
#define NEVA_FILE_LOCK_MAGIC 0x314B4C46U // "FLK1"
#define NEVA_MOUNT_PROVIDER_MAGIC 0x31504D4EU // "NMP1"
#define NEVA_MOUNT_HEALTH_MAGIC 0x31484D4EU // "NMH1"
#define NEVA_PAGER_FILE_MAGIC 0x3146504EU // "NPF1"
#define NEVA_PAGER_CACHE_INFO_MAGIC 0x3143504EU // "NPC1"

#define NEVA_FS_PATH_MAX 1024U
#define NEVA_FS_COMPONENT_MAX 255U
#define NEVA_FS_SYMLINK_DEPTH_MAX 16U
#define NEVA_FS_EXPANDED_PATH_MAX 4096U
#define NEVA_FS_ENUM_MAX 64U
#define NEVA_FS_CONTROL_DATA_MAX 4096U
#define NEVA_FS_IO_REGION_MAX (256U * 1024U)
#define NEVA_NAMESPACE_MOUNTS_MAX 64U
#define NEVA_NAMESPACE_GRANTS_MAX 64U

typedef enum {
    NAMESPACE_RPC_QUERY = 1,
    NAMESPACE_RPC_DERIVE = 2,
    NAMESPACE_RPC_RESOLVE = 3,
    NAMESPACE_RPC_CREATE = 4,
    NAMESPACE_RPC_UNLINK = 5,
    NAMESPACE_RPC_RENAME = 6,
    NAMESPACE_RPC_LINK = 7,
    NAMESPACE_RPC_STAT = 8,
    NAMESPACE_RPC_REPLACE_MOUNTS = 9,
} NamespaceRpc;

typedef enum {
    DIRECTORY_RPC_QUERY = 1,
    DIRECTORY_RPC_LOOKUP = 2,
    DIRECTORY_RPC_ENUMERATE = 3,
    DIRECTORY_RPC_CREATE = 4,
    DIRECTORY_RPC_REMOVE = 5,
    DIRECTORY_RPC_SET_METADATA = 6,
    DIRECTORY_RPC_RENAME = 7,
    DIRECTORY_RPC_LINK = 8,
    // Payload: NevaFsMutationV1 with kind = NEVA_FS_KIND_SYMLINK,
    // name_offset/name_length for link name, reserved[0] = target_offset,
    // reserved[1] = target_length.
    DIRECTORY_RPC_SYMLINK = 9,
    DIRECTORY_RPC_SYNC = 10,
} DirectoryRpc;

typedef enum {
    REMOTE_FILE_RPC_QUERY = 1,
    REMOTE_FILE_RPC_READ_AT = 2,
    REMOTE_FILE_RPC_WRITE_AT = 3,
    REMOTE_FILE_RPC_OPEN_DESCRIPTION = 4,
    REMOTE_FILE_RPC_RESIZE = 5,
    REMOTE_FILE_RPC_SYNC = 6,
    REMOTE_FILE_RPC_SET_METADATA = 7,
    REMOTE_FILE_RPC_OPEN_PAGER = 8,
    // Advisory file locking using NevaFileLockV1 (magic NEVA_FILE_LOCK_MAGIC).
    REMOTE_FILE_RPC_LOCK = 9,
    // Read symlink target bytes into the call reply payload.
    REMOTE_FILE_RPC_READLINK = 10,
} RemoteFileRpc;

typedef enum {
    FILE_DESCRIPTION_RPC_QUERY = 1,
    FILE_DESCRIPTION_RPC_READ = 2,
    FILE_DESCRIPTION_RPC_WRITE = 3,
    FILE_DESCRIPTION_RPC_SEEK = 4,
    FILE_DESCRIPTION_RPC_SYNC = 5,
} FileDescriptionRpc;

typedef enum {
    MOUNT_PROVIDER_RPC_QUERY = 1,
    MOUNT_PROVIDER_RPC_OPEN_ROOT = 2,
    MOUNT_PROVIDER_RPC_HEALTH = 3,
    MOUNT_PROVIDER_RPC_FLUSH = 4,
    MOUNT_PROVIDER_RPC_REMOUNT_READ_ONLY = 5,
    MOUNT_PROVIDER_RPC_PREPARE_UNMOUNT = 6,
} MountProviderRpc;

typedef enum {
    PAGER_FILE_RPC_QUERY = 1,
    PAGER_FILE_RPC_CREATE_VM_OBJECT = 2,
    PAGER_FILE_RPC_RESERVED_EXECUTABLE_SNAPSHOT = 3,
    PAGER_FILE_RPC_QUERY_CACHE = 4,
} PagerFileRpc;

typedef enum {
    NEVA_FS_KIND_FILE = 1,
    NEVA_FS_KIND_DIRECTORY = 2,
    NEVA_FS_KIND_SYMLINK = 3,
    NEVA_FS_KIND_DEVICE = 4,
} NevaFsKind;

typedef enum {
    NEVA_MOUNT_HEALTH_READY = 1,
    NEVA_MOUNT_HEALTH_DEGRADED = 2,
    NEVA_MOUNT_HEALTH_READ_ONLY = 3,
    NEVA_MOUNT_HEALTH_FAILED = 4,
} NevaMountHealthState;

#define NEVA_RESOLVE_FLAG_NOFOLLOW (1U << 0)
#define NEVA_RESOLVE_FLAG_BENEATH (1U << 1)
#define NEVA_RESOLVE_FLAG_NO_XDEV (1U << 2)
#define NEVA_RESOLVE_FLAG_DIRECTORY (1U << 3)
#define NEVA_RESOLVE_FLAGS_MASK \
    (NEVA_RESOLVE_FLAG_NOFOLLOW | NEVA_RESOLVE_FLAG_BENEATH \
     | NEVA_RESOLVE_FLAG_NO_XDEV | NEVA_RESOLVE_FLAG_DIRECTORY)

#define NEVA_OPEN_FLAG_CREATE (1U << 0)
#define NEVA_OPEN_FLAG_EXCLUSIVE (1U << 1)
#define NEVA_OPEN_FLAG_TRUNCATE (1U << 2)
#define NEVA_OPEN_FLAGS_MASK \
    (NEVA_OPEN_FLAG_CREATE | NEVA_OPEN_FLAG_EXCLUSIVE | NEVA_OPEN_FLAG_TRUNCATE)

#define NEVA_ENUM_FLAG_RESTART (1U << 0)
#define NEVA_ENUM_FLAGS_MASK NEVA_ENUM_FLAG_RESTART

#define NEVA_FILE_FLAG_IMMUTABLE (1U << 0)
#define NEVA_FILE_FLAG_APPEND_ONLY (1U << 1)
#define NEVA_FILE_FLAG_SYMLINK (1U << 2)
#define NEVA_FILE_FLAGS_MASK \
    (NEVA_FILE_FLAG_IMMUTABLE | NEVA_FILE_FLAG_APPEND_ONLY \
     | NEVA_FILE_FLAG_SYMLINK)

typedef enum {
    NEVA_FILE_LOCK_SHARED = 1,
    NEVA_FILE_LOCK_EXCLUSIVE = 2,
    NEVA_FILE_LOCK_UNLOCK = 3,
    NEVA_FILE_LOCK_GETLK = 4,
} NevaFileLockOp;

#define NEVA_FILE_LOCK_FLAG_NONBLOCK (1U << 0)
#define NEVA_FILE_LOCK_FLAGS_MASK NEVA_FILE_LOCK_FLAG_NONBLOCK

#define NEVA_MOUNT_FLAG_READ_ONLY (1U << 0)
#define NEVA_MOUNT_FLAG_EXECUTABLE (1U << 1)
#define NEVA_MOUNT_FLAGS_MASK (NEVA_MOUNT_FLAG_READ_ONLY | NEVA_MOUNT_FLAG_EXECUTABLE)

#define NEVA_PAGER_FLAG_READ (1U << 0)
#define NEVA_PAGER_FLAG_WRITE_SHARED (1U << 1)
#define NEVA_PAGER_FLAG_EXECUTE (1U << 2)
#define NEVA_PAGER_FLAGS_MASK \
    (NEVA_PAGER_FLAG_READ | NEVA_PAGER_FLAG_WRITE_SHARED | NEVA_PAGER_FLAG_EXECUTE)

#define NEVA_METADATA_FIELD_MODE (1U << 0)
#define NEVA_METADATA_FIELD_MTIME (1U << 1)
#define NEVA_METADATA_FIELD_UID (1U << 2)
#define NEVA_METADATA_FIELD_GID (1U << 3)
#define NEVA_METADATA_FIELDS_MASK \
    (NEVA_METADATA_FIELD_MODE | NEVA_METADATA_FIELD_MTIME \
     | NEVA_METADATA_FIELD_UID | NEVA_METADATA_FIELD_GID)
#define NEVA_DIRECTORY_INFO_FLAG_HAS_MODE (1U << 0)
#define NEVA_DIRECTORY_INFO_FLAG_HAS_OWNER (1U << 1)
#define NEVA_MUTATION_FLAG_SET_OWNER (1U << 0)
#define NEVA_MUTATION_FLAGS_MASK NEVA_MUTATION_FLAG_SET_OWNER

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint64_t namespace_id;
    uint32_t generation;
    uint32_t mount_generation;
    uint32_t rights;
    uint16_t mount_count;
    uint16_t grant_count;
    uint64_t root_provider_id;
    uint64_t root_object_id;
    uint32_t total_blocks;
    uint32_t free_blocks;
    uint32_t total_inodes;
    uint32_t free_inodes;
} NevaNamespaceInfoV1;

// Path bytes live in the call payload at path_offset and are not NUL-terminated.
// start_handle is a Directory or zero for the immutable namespace root.
typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t start_handle;
    uint32_t path_offset;
    uint16_t path_length;
    uint16_t reserved0;
    uint32_t resolve_flags;
    uint32_t open_flags;
    uint32_t requested_rights;
    uint32_t expected_namespace_generation;
    uint64_t reserved[2];
} NevaFsResolveV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t directory_handle;
    uint32_t name_offset;
    uint16_t name_length;
    uint16_t kind;
    uint32_t flags;
    uint32_t requested_rights;
    uint32_t mode;
    uint32_t expected_directory_generation;
    uint16_t owner_uid;
    uint16_t owner_gid;
    uint64_t reserved[2];
} NevaFsMutationV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t source_directory_handle;
    uint32_t source_name_offset;
    uint16_t source_name_length;
    uint16_t reserved0;
    uint32_t target_directory_handle;
    uint32_t target_name_offset;
    uint16_t target_name_length;
    uint16_t reserved1;
    uint32_t source_generation;
    uint32_t target_generation;
    uint32_t flags;
    uint32_t reserved2;
    uint64_t reserved3;
} NevaFsRenameV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint64_t volume_id;
    uint64_t object_id;
    uint32_t object_generation;
    uint32_t directory_generation;
    uint32_t rights;
    uint32_t flags;
    uint32_t mode;
    uint16_t uid;
    uint16_t gid;
    uint64_t mtime_sec;
    uint64_t ctime_sec;
} NevaDirectoryInfoV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint64_t provider_id;
    uint64_t directory_id;
    uint32_t directory_generation;
    uint16_t entry_capacity;
    uint16_t entry_count;
    uint32_t data_region_handle;
    uint32_t data_offset;
    uint32_t data_length;
    uint32_t flags;
    uint64_t cookie;
} NevaDirectoryEnumerateV1;

typedef struct {
    uint64_t object_id;
    uint32_t object_generation;
    uint16_t kind;
    uint16_t name_length;
    uint32_t name_offset;
    uint32_t rights;
    uint64_t byte_size;
    uint64_t cookie;
    uint64_t reserved;
} NevaDirectoryEntryV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint64_t volume_id;
    uint64_t object_id;
    uint32_t object_generation;
    uint32_t rights;
    uint64_t byte_size;
    uint64_t change_generation;
    // May carry POSIX S_IFMT type bits (S_IFREG/S_IFDIR/S_IFLNK/S_IFIFO)
    // alongside permission bits.
    uint32_t mode;
    uint16_t uid;
    uint16_t gid;
    uint16_t link_count;
    uint16_t flags;
    uint32_t mtime_sec;
} NevaRemoteFileInfoV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint64_t offset;
    uint32_t data_region_handle;
    uint32_t data_offset;
    uint32_t data_length;
    uint32_t flags;
    uint64_t expected_change_generation;
    uint64_t absolute_deadline_ns;
    uint64_t reserved;
} NevaFileIoV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint64_t byte_size;
    uint64_t expected_change_generation;
    uint32_t flags;
    uint32_t reserved;
} NevaFileResizeV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t fields;
    uint32_t mode;
    uint64_t expected_change_generation;
    uint64_t mtime_sec;
    uint32_t owner_uid;
    uint32_t owner_gid;
} NevaFileMetadataV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t op;
    uint32_t flags;
    uint64_t start;
    uint64_t length;
    uint32_t holder_pid;
    uint32_t holder_op;
} NevaFileLockV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint64_t volume_id;
    uint64_t root_object_id;
    uint32_t volume_generation;
    uint32_t root_generation;
    uint32_t flags;
    uint32_t health_generation;
    uint8_t volume_identity[16];
    uint64_t reserved;
} NevaMountProviderInfoV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t state;
    uint32_t generation;
    int32_t last_error;
    uint32_t flags;
    uint64_t dirty_bytes;
    uint32_t total_blocks;
    uint32_t free_blocks;
    uint32_t total_inodes;
    uint32_t free_inodes;
} NevaMountHealthV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint64_t volume_id;
    uint64_t object_id;
    uint32_t object_generation;
    uint32_t maximum_protection;
    uint64_t byte_size;
    uint64_t pager_port_identity;
    uint32_t flags;
    uint32_t reserved;
    uint64_t reserved1;
} NevaPagerFileInfoV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t flags;
    uint32_t quota_pages;
    uint64_t volume_id;
    uint64_t object_id;
    uint64_t object_generation;
    uint64_t resident_entries;
    uint64_t cache_hits;
    uint64_t cache_misses;
    uint64_t cache_evictions;
    uint64_t policy_evictions;
    uint64_t busy_victims;
} NevaPagerCacheInfoV1;

_Static_assert(sizeof(NevaNamespaceInfoV1) == 64,
               "NevaNamespaceInfoV1 layout changed");
_Static_assert(sizeof(NevaFsResolveV1) == 56,
               "NevaFsResolveV1 layout changed");
_Static_assert(sizeof(NevaFsMutationV1) == 56,
               "NevaFsMutationV1 layout changed");
_Static_assert(sizeof(NevaFsRenameV1) == 56,
               "NevaFsRenameV1 layout changed");
_Static_assert(sizeof(NevaDirectoryInfoV1) == 64,
               "NevaDirectoryInfoV1 layout changed");
_Static_assert(sizeof(NevaDirectoryEnumerateV1) == 56,
               "NevaDirectoryEnumerateV1 layout changed");
_Static_assert(sizeof(NevaDirectoryEntryV1) == 48,
               "NevaDirectoryEntryV1 layout changed");
_Static_assert(sizeof(NevaRemoteFileInfoV1) == 64,
               "NevaRemoteFileInfoV1 layout changed");
_Static_assert(sizeof(NevaFileIoV1) == 56,
               "NevaFileIoV1 layout changed");
_Static_assert(sizeof(NevaFileResizeV1) == 32,
               "NevaFileResizeV1 layout changed");
_Static_assert(sizeof(NevaFileMetadataV1) == 40,
               "NevaFileMetadataV1 layout changed");
_Static_assert(sizeof(NevaFileLockV1) == 40,
               "NevaFileLockV1 layout changed");
_Static_assert(sizeof(NevaMountProviderInfoV1) == 64,
               "NevaMountProviderInfoV1 layout changed");
_Static_assert(sizeof(NevaMountHealthV1) == 48,
               "NevaMountHealthV1 layout changed");
_Static_assert(sizeof(NevaPagerFileInfoV1) == 64,
               "NevaPagerFileInfoV1 layout changed");
_Static_assert(sizeof(NevaPagerCacheInfoV1) == 88,
               "NevaPagerCacheInfoV1 layout changed");
