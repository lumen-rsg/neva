//
// nevfs — Neva Filesystem on-disk format and runtime types
//
#pragma once

#include "vfs.h"
#include "block.h"
#include "spinlock.h"
#include <stdint.h>

// ============================================================================
// Constants
// ============================================================================

#define NEVFS_MAGIC         0x4E564653   // "NVFS"
#define NEVFS_VERSION       1
#define NEVFS_BLOCK_SIZE    4096
#define NEVFS_INODE_SIZE    128
#define NEVFS_BLOCKS_PER_GROUP  8192
#define NEVFS_INODES_PER_GROUP  2048
#define NEVFS_ROOT_INO      2
#define NEVFS_SYMLINK_MAX   8           // Max symlink recursion depth
#define NEVFS_NAME_MAX      255

// File types (d_file_type in directory entries)
#define NEVFS_FT_REG        1
#define NEVFS_FT_DIR        2
#define NEVFS_FT_LNK        3

// Mode bits (i_mode)
#define NEVFS_S_IFMT        0xF000
#define NEVFS_S_IFREG       0x8000
#define NEVFS_S_IFDIR       0x4000
#define NEVFS_S_IFLNK       0xA000
#define NEVFS_S_IRUSR       0x0100
#define NEVFS_S_IWUSR       0x0080
#define NEVFS_S_IXUSR       0x0040
#define NEVFS_S_IRGRP       0x0020
#define NEVFS_S_IWGRP       0x0010
#define NEVFS_S_IXGRP       0x0008
#define NEVFS_S_IROTH       0x0004
#define NEVFS_S_IWOTH       0x0002
#define NEVFS_S_IXOTH       0x0001

// File flags (i_flags)
#define NEVFS_FL_IMMUTABLE  0x0001
#define NEVFS_FL_APPEND     0x0002
#define NEVFS_FL_SYNC       0x0004
#define NEVFS_FL_NOATIME    0x0008

// Access check flags
#define NEVFS_ACCESS_READ   1
#define NEVFS_ACCESS_WRITE  2
#define NEVFS_ACCESS_EXEC   4

// Block pointer indices
#define NEVFS_IND_BLOCK     12
#define NEVFS_DIND_BLOCK    13
#define NEVFS_N_BLOCKS      14

// Inodes per block
#define NEVFS_INODES_PER_BLOCK  (NEVFS_BLOCK_SIZE / NEVFS_INODE_SIZE)
// Block pointers per indirect block
#define NEVFS_PTRS_PER_BLOCK    (NEVFS_BLOCK_SIZE / 4)

// ============================================================================
// On-Disk Structures (packed, little-endian)
// ============================================================================

#pragma pack(push, 1)

typedef struct {
    uint32_t s_magic;
    uint32_t s_version;
    uint32_t s_block_size;
    uint32_t s_blocks_count;
    uint32_t s_inodes_count;
    uint32_t s_free_blocks;
    uint32_t s_free_inodes;
    uint32_t s_first_data_block;
    uint32_t s_blocks_per_group;
    uint32_t s_inodes_per_group;
    uint32_t s_inode_size;
    uint32_t s_mount_count;
    uint8_t  s_uuid[16];
    char     s_volume_name[64];
    uint64_t s_create_time;
    uint64_t s_last_mount_time;
    uint64_t s_last_write_time;
    uint8_t  s_reserved[82];           // Pad to 256 bytes
} NevfsSuperblock;                     // 256 bytes

typedef struct {
    uint32_t bg_block_bitmap;
    uint32_t bg_inode_bitmap;
    uint32_t bg_inode_table;
    uint16_t bg_free_blocks;
    uint16_t bg_free_inodes;
    uint16_t bg_used_dirs;
    uint8_t  bg_reserved[18];
} NevfsGroupDesc;                      // 32 bytes

typedef struct {
    uint16_t i_mode;
    uint16_t i_uid;
    uint32_t i_size;
    uint64_t i_atime;
    uint64_t i_mtime;
    uint64_t i_ctime;
    uint16_t i_gid;
    uint16_t i_links_count;
    uint32_t i_blocks;
    uint32_t i_flags;
    uint32_t i_block[NEVFS_N_BLOCKS];
    uint32_t i_generation;
    uint32_t i_size_high;
    uint8_t  i_reserved[20];
} NevfsInode;                          // 128 bytes

typedef struct {
    uint32_t d_inode;
    uint16_t d_rec_len;
    uint8_t  d_name_len;
    uint8_t  d_file_type;
    // d_name follows (not null-terminated)
} NevfsDirEntry;                       // 8 bytes + name

#pragma pack(pop)

// ============================================================================
// Runtime Types (in-memory)
// ============================================================================

typedef struct NevfsVolume {
    IVfs          interface;           // MUST be first
    IBlockDevice* dev;
    uint32_t      block_size;
    uint32_t      sectors_per_block;
    uint32_t      inodes_per_group;
    uint32_t      blocks_per_group;
    uint16_t      inode_size;
    uint32_t      num_groups;
    uint32_t      first_data_block;
    uint32_t      blocks_count;
    uint32_t      inodes_count;
    NevfsGroupDesc* gdt;              // Cached group descriptor table
    SpinLock      lock;               // Protects bitmap/inode allocation
    SpinLock      mutation_lock;      // Serializes journaled namespace/data changes
    struct FsJournal* journal;
    int           failed;
    NevfsSuperblock sb;               // Cached superblock
} NevfsVolume;

typedef struct NevfsFile {
    IFile         interface;           // MUST be first
    IBlockDevice* dev;
    NevfsVolume*  volume;
    uint32_t      inode_num;
    NevfsInode    inode;               // Cached inode
    uint64_t      position;
    int           writable;            // 1 = opened for write
} NevfsFile;

// ============================================================================
// Public API
// ============================================================================

// Mount a nevfs filesystem from a block device. Returns NULL on failure.
IVfs* nevfs_mount(IBlockDevice* dev);

// Get current time as a simple monotonic millisecond count (for timestamps).
extern uint64_t scheduler_uptime_ticks_get(void);
