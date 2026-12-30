//
// ext4 — Read-only ext4 filesystem driver for Neva OS
//
// Implements IVfs/IFile interfaces for reading files from ext4 filesystems.
// Uses extent trees for block mapping (no indirect block support).
// Write operations are not supported.
//

#include "vfs.h"
#include "block.h"
#include "object.h"
#include "handle.h"
#include "debug.h"
#include "pmm.h"
#include "mmu.h"
#include "thread.h"
#include "user_access.h"
#include "vfs_user_access.h"
#include "fs_format.h"
#include <stdint.h>
#include <stddef.h>

// ============================================================================
// On-Disk Structures (all little-endian, packed)
// ============================================================================

#pragma pack(push, 1)

// Ext4 Superblock — first 128 bytes (located at byte offset 1024)
typedef struct {
    uint32_t s_inodes_count;          // 0
    uint32_t s_blocks_count_lo;       // 4
    uint32_t s_r_blocks_count_lo;     // 8
    uint32_t s_free_blocks_count_lo;  // 12
    uint32_t s_free_inodes_count;     // 16
    uint32_t s_first_data_block;      // 20  — 0 or 1 depending on block_size
    uint32_t s_log_block_size;        // 24  — block_size = 1024 << this
    uint32_t s_log_cluster_size;      // 28
    uint32_t s_blocks_per_group;      // 32
    uint32_t s_clusters_per_group;    // 36
    uint32_t s_inodes_per_group;      // 40
    uint32_t s_mtime;                 // 44
    uint32_t s_wtime;                 // 48
    uint16_t s_mnt_count;             // 52
    uint16_t s_max_mnt_count;         // 54
    uint16_t s_magic;                 // 56  — must be 0xEF53
    uint16_t s_state;                 // 58
    uint16_t s_errors;                // 60
    uint16_t s_minor_rev_level;       // 62
    uint32_t s_lastcheck;             // 64
    uint32_t s_checkinterval;         // 68
    uint32_t s_creator_os;            // 72
    uint32_t s_rev_level;             // 76
    uint16_t s_def_resuid;            // 80
    uint16_t s_def_resgid;            // 82
    uint32_t s_first_ino;             // 84  — first non-reserved inode (usually 11)
    uint16_t s_inode_size;            // 88  — typically 256
    uint16_t s_block_group_nr;        // 90
    uint32_t s_feature_compat;        // 92
    uint32_t s_feature_incompat;      // 96  — must have 0x40 (extents)
    uint32_t s_feature_ro_compat;     // 100
    uint8_t  s_uuid[16];              // 104
    char     s_volume_name[16];       // 120
} Ext4Superblock;

// Block Group Descriptor (32 bytes each)
typedef struct {
    uint32_t bg_block_bitmap_lo;      // 0
    uint32_t bg_inode_bitmap_lo;      // 4
    uint32_t bg_inode_table_lo;       // 8   — block number of inode table start
    uint16_t bg_free_blocks_count_lo; // 12
    uint16_t bg_free_inodes_count_lo; // 14
    uint16_t bg_used_dirs_count_lo;   // 16
    uint16_t bg_flags;                // 18
    uint32_t bg_exclude_bitmap_lo;    // 20
    uint16_t bg_block_bitmap_csum_lo; // 24
    uint16_t bg_inode_bitmap_csum_lo; // 26
    uint16_t bg_itable_unused_lo;     // 28
    uint16_t bg_checksum;             // 30
} Ext4BlockGroupDescriptor;

// Inode (size from superblock s_inode_size, typically 256)
typedef struct {
    uint16_t i_mode;                  // 0   — 0x8000=regular, 0x4000=directory
    uint16_t i_uid;                   // 2
    uint32_t i_size_lo;               // 4   — file size in bytes
    uint32_t i_atime;                 // 8
    uint32_t i_ctime;                 // 12
    uint32_t i_mtime;                 // 16
    uint32_t i_dtime;                 // 20
    uint16_t i_gid;                   // 24
    uint16_t i_links_count;           // 26
    uint32_t i_blocks_lo;             // 28  — 512-byte sector count
    uint32_t i_flags;                 // 32
    uint32_t i_osd1;                  // 36
    uint32_t i_block[15];             // 40  — extent tree root
    uint32_t i_generation;            // 100
    uint32_t i_file_acl_lo;           // 104
    uint32_t i_size_high;             // 108
    uint32_t i_obso_faddr;            // 112
    uint8_t  i_osd2[12];              // 116
} Ext4Inode;

// Extent tree header (12 bytes)
typedef struct {
    uint16_t eh_magic;                // 0   — 0xA30A
    uint16_t eh_entries;              // 2   — number of valid entries
    uint16_t eh_max;                  // 4   — capacity
    uint16_t eh_depth;                // 6   — 0=leaf, >0=index
    uint32_t eh_generation;           // 8
} Ext4ExtentHeader;

// Extent entry (leaf, 12 bytes)
typedef struct {
    uint32_t ee_block;                // 0   — first logical block
    uint16_t ee_len;                  // 4   — number of blocks
    uint16_t ee_start_hi;             // 6   — upper 16 bits of physical block
    uint32_t ee_start_lo;             // 8   — lower 32 bits of physical block
} Ext4Extent;

// Extent index entry (intermediate, 12 bytes)
typedef struct {
    uint32_t ei_block;                // 0   — logical block
    uint32_t ei_leaf_lo;              // 4   — lower 32 bits of child block
    uint16_t ei_leaf_hi;              // 8   — upper 16 bits of child block
    uint16_t ei_unused;               // 10
} Ext4ExtentIdx;

// Directory entry (ext4_dir_entry_2, variable length)
typedef struct {
    uint32_t inode;                   // 0   — 0 = unused
    uint16_t rec_len;                 // 4   — total size of this entry
    uint8_t  name_len;                // 6
    uint8_t  file_type;               // 7   — 1=regular, 2=directory
    char     name[];                  // 8   — name_len bytes, NOT null-terminated
} Ext4DirEntry;

// htree root info (8 bytes, embedded after fake . and .. entries in first dir block)
typedef struct {
    uint32_t reserved_zero;
    uint8_t  hash_version;     // 0=legacy, 1=half_md4, 2=tea
    uint8_t  info_length;      // typically 8
    uint8_t  indirect_levels;  // tree depth (0 = single level)
    uint8_t  unused_flags;
} Ext4DxRootInfo;

_Static_assert(sizeof(Ext4DxRootInfo) == 8, "Ext4DxRootInfo must be 8 bytes");

// htree node info (8 bytes, at start of non-root index/leaf blocks)
typedef struct {
    uint32_t reserved_zero;
    uint8_t  hash_version;
    uint8_t  info_length;
    uint8_t  indirect_levels;
    uint8_t  unused_flags;
} Ext4DxNodeInfo;

_Static_assert(sizeof(Ext4DxNodeInfo) == 8, "Ext4DxNodeInfo must be 8 bytes");

// htree entry (8 bytes, array follows root/node info)
typedef struct {
    uint32_t hash;     // hash value
    uint32_t block;    // block number of child node or leaf directory block
} Ext4DxEntry;

_Static_assert(sizeof(Ext4DxEntry) == 8, "Ext4DxEntry must be 8 bytes");

#pragma pack(pop)

// Feature flags
#define EXT4_FEATURE_INCOMPAT_EXTENTS  0x0040
#define EXT4_FEATURE_INCOMPAT_FILETYPE 0x0002
#define EXT4_FEATURE_COMPAT_DIR_INDEX  0x0020
#define EXT4_FEATURE_RO_COMPAT_SPARSE_SUPER 0x0001
#define EXT4_FEATURE_RO_COMPAT_LARGE_FILE   0x0002

// Inode flag: directory uses htree indexing
#define EXT4_INDEX_FL                  0x1000

// htree hash algorithm versions
#define DX_HASH_LEGACY              0
#define DX_HASH_HALF_MD4            1
#define DX_HASH_TEA                 2
#define DX_HASH_LEGACY_UNSIGNED     3
#define DX_HASH_HALF_MD4_UNSIGNED   4
#define DX_HASH_TEA_UNSIGNED        5

// Maximum htree depth to prevent runaway traversal
#define DX_MAX_TREE_DEPTH           2

// File type constants from directory entries
#define EXT4_FT_REG_FILE   1
#define EXT4_FT_DIR        2
#define EXT4_FT_SYMLINK    7

// Inode mode type masks
#define S_IFMT             0xF000
#define S_IFLNK            0xA000
#define S_IFREG            0x8000
#define S_IFDIR            0x4000

// Inode mode permission bits (owner)
#define S_IRUSR            0x0100
#define S_IWUSR            0x0080
#define S_IXUSR            0x0040
#define S_IRGRP            0x0020
#define S_IXGRP            0x0008
#define S_IROTH            0x0004
#define S_IXOTH            0x0001

#define EXT4_ACCESS_READ   1
#define EXT4_ACCESS_EXEC   2

// Max symlink resolution depth (prevents infinite loops)
#define SYMLINK_MAX_DEPTH  8

// ============================================================================
// Runtime Data Structures
// ============================================================================

typedef struct Ext4Volume Ext4Volume;
typedef struct Ext4File   Ext4File;

struct Ext4Volume {
    IVfs          interface;           // MUST be first
    IBlockDevice* dev;
    uint32_t      block_size;          // 1024, 2048, or 4096
    uint32_t      sectors_per_block;   // block_size / 512
    uint32_t      inodes_per_group;
    uint32_t      blocks_per_group;
    uint16_t      inode_size;          // from superblock (typically 256)
    uint32_t      first_data_block;    // 0 or 1 depending on block_size
    uint32_t      num_block_groups;
    uint32_t      total_blocks;
    uint32_t      total_inodes;
    Ext4BlockGroupDescriptor* bgdt;   // cached block group descriptor table
};

struct Ext4File {
    IFile         interface;           // MUST be first
    IBlockDevice* dev;
    Ext4Volume*   volume;
    uint64_t      file_size;
    uint64_t      position;
    uint32_t      extent_root[15];    // cached from inode i_block[15]
};

// Parsed directory entry result
typedef struct {
    uint32_t inode_number;
    uint32_t file_size;
    uint8_t  file_type;
    uint16_t mode;              // inode i_mode (type + permissions)
    uint16_t uid;               // inode i_uid
    uint16_t gid;               // inode i_gid
    char     name[256];
} Ext4DirEntryParsed;

static int ext4_entry_accessible_by_caller(const Ext4DirEntryParsed* entry,
                                            int want) {
    if (!entry || entry->file_type != EXT4_FT_REG_FILE) return 0;

    NevaThread* current = scheduler_current_thread();
    uint16_t euid = current ? current->euid : 0;
    if (euid == 0) {
        return (want & EXT4_ACCESS_EXEC) == 0
            || (entry->mode & (S_IXUSR | S_IXGRP | S_IXOTH)) != 0;
    }

    uint16_t read_bit = S_IROTH;
    uint16_t exec_bit = S_IXOTH;
    if (euid == entry->uid) {
        read_bit = S_IRUSR;
        exec_bit = S_IXUSR;
    } else {
        int in_group = current->egid == entry->gid;
        for (int i = 0; i < current->ngroups && !in_group; i++) {
            if (current->groups[i] == entry->gid) in_group = 1;
        }
        if (in_group) {
            read_bit = S_IRGRP;
            exec_bit = S_IXGRP;
        }
    }

    if ((want & EXT4_ACCESS_READ) && !(entry->mode & read_bit)) return 0;
    if ((want & EXT4_ACCESS_EXEC) && !(entry->mode & exec_bit)) return 0;
    return 1;
}

// ============================================================================
// Helpers
// ============================================================================

static inline const IBlockDeviceVTable* blk_vt(IBlockDevice* dev) {
    return (const IBlockDeviceVTable*)dev->base.vtable;
}

static inline uint16_t rd16(const void* p) {
    const uint8_t* b = (const uint8_t*)p;
    return (uint16_t)(b[0] | (b[1] << 8));
}

static inline uint32_t rd32(const void* p) {
    const uint8_t* b = (const uint8_t*)p;
    return (uint32_t)(b[0] | (b[1] << 8) | (b[2] << 16) | (b[3] << 24));
}

extern void* kmalloc(size_t size);
extern void  kfree(void* ptr);

// ============================================================================
// Block I/O
// ============================================================================

static int ext4_read_block(IBlockDevice* dev, const Ext4Volume* vol,
                           uint32_t block_num, void* buf) {
    if (block_num >= vol->total_blocks) return -1;
    uint64_t sector64 = (uint64_t)block_num * vol->sectors_per_block;
    if (sector64 > UINT32_MAX) return -1;
    uint32_t sector = (uint32_t)sector64;
    int r = blk_vt(dev)->read(dev, sector, buf, vol->sectors_per_block);
    return (r < 0) ? -1 : 0;
}

// ============================================================================
// Inode Reading
// ============================================================================

static int ext4_read_inode(IBlockDevice* dev, const Ext4Volume* vol,
                           uint32_t inode_num, void* inode_buf) {
    if (inode_num == 0 || inode_num > vol->total_inodes) return -1;

    uint32_t group = (inode_num - 1) / vol->inodes_per_group;
    uint32_t index = (inode_num - 1) % vol->inodes_per_group;

    if (group >= vol->num_block_groups) return -1;

    uint32_t inode_table_block = vol->bgdt[group].bg_inode_table_lo;
    uint64_t byte_offset = (uint64_t)index * vol->inode_size;
    uint64_t block_offset = byte_offset / vol->block_size;
    uint32_t offset_in_block = (uint32_t)(byte_offset % vol->block_size);

    if ((uint64_t)inode_table_block + block_offset >= vol->total_blocks) return -1;
    uint8_t* block_buf = (uint8_t*)kmalloc(vol->block_size);
    if (!block_buf) return -1;
    if (ext4_read_block(dev, vol, (uint32_t)((uint64_t)inode_table_block + block_offset), block_buf) < 0) {
        kfree(block_buf);
        return -1;
    }

    // Zero caller's Ext4Inode buffer and copy at most sizeof(Ext4Inode) bytes
    // (while still honoring vol->inode_size for on-disk stride calculations).
    uint8_t* dst = (uint8_t*)inode_buf;
    for (size_t i = 0; i < sizeof(Ext4Inode); i++) dst[i] = 0;
    uint32_t copy_size = vol->inode_size < (uint32_t)sizeof(Ext4Inode)
        ? vol->inode_size : (uint32_t)sizeof(Ext4Inode);
    if (offset_in_block + copy_size <= vol->block_size) {
        // Fits in one block
        const uint8_t* src = block_buf + offset_in_block;
        for (uint32_t i = 0; i < copy_size; i++) dst[i] = src[i];
    } else {
        // Spans two blocks
        if ((uint64_t)inode_table_block + block_offset + 1 >= vol->total_blocks) {
            kfree(block_buf);
            return -1;
        }
        uint32_t first_part = vol->block_size - offset_in_block;
        const uint8_t* src = block_buf + offset_in_block;
        for (uint32_t i = 0; i < first_part; i++) dst[i] = src[i];

        uint8_t* block_buf2 = (uint8_t*)kmalloc(vol->block_size);
        if (!block_buf2) {
            kfree(block_buf);
            return -1;
        }
        if (ext4_read_block(dev, vol, (uint32_t)((uint64_t)inode_table_block + block_offset + 1), block_buf2) < 0) {
            kfree(block_buf2);
            kfree(block_buf);
            return -1;
        }
        for (uint32_t i = 0; i < copy_size - first_part; i++)
            dst[first_part + i] = block_buf2[i];
        kfree(block_buf2);
    }
    kfree(block_buf);
    return 0;
}

// ============================================================================
// Extent Tree Traversal
// ============================================================================

static int ext4_validate_extent_node(IBlockDevice* dev, const Ext4Volume* vol,
                                     const void* node, uint32_t node_size,
                                     uint16_t expected_depth) {
    if (!node || node_size < sizeof(Ext4ExtentHeader)) return -1;
    const Ext4ExtentHeader* header = (const Ext4ExtentHeader*)node;
    uint16_t entries = rd16(&header->eh_entries);
    uint16_t maximum = rd16(&header->eh_max);
    uint16_t depth = rd16(&header->eh_depth);
    uint16_t capacity = (uint16_t)((node_size - sizeof(*header))
                                   / sizeof(Ext4Extent));
    if (rd16(&header->eh_magic) != 0xA30A || depth != expected_depth
        || depth > 5 || entries > maximum || maximum > capacity) {
        return -1;
    }

    uint64_t previous_end = 0;
    if (depth == 0) {
        const Ext4Extent* extents = (const Ext4Extent*)((const uint8_t*)node
                                                        + sizeof(*header));
        for (uint16_t i = 0; i < entries; i++) {
            uint32_t logical = rd32(&extents[i].ee_block);
            uint16_t length = rd16(&extents[i].ee_len);
            uint32_t physical = rd32(&extents[i].ee_start_lo);
            if (length == 0 || rd16(&extents[i].ee_start_hi) != 0
                || logical < previous_end
                || (uint64_t)logical + length > UINT32_MAX
                || physical == 0
                || (uint64_t)physical + length > vol->total_blocks) {
                return -1;
            }
            previous_end = (uint64_t)logical + length;
        }
        return 0;
    }

    const Ext4ExtentIdx* indexes = (const Ext4ExtentIdx*)((const uint8_t*)node
                                                           + sizeof(*header));
    uint32_t previous_key = 0;
    for (uint16_t i = 0; i < entries; i++) {
        uint32_t key = rd32(&indexes[i].ei_block);
        uint32_t child = rd32(&indexes[i].ei_leaf_lo);
        if ((i > 0 && key <= previous_key) || rd16(&indexes[i].ei_leaf_hi) != 0
            || child == 0 || child >= vol->total_blocks) {
            return -1;
        }
        uint8_t* child_node = (uint8_t*)kmalloc(vol->block_size);
        if (!child_node) return -1;
        int result = ext4_read_block(dev, vol, child, child_node) < 0
            ? -1 : ext4_validate_extent_node(dev, vol, child_node,
                                             vol->block_size, depth - 1);
        kfree(child_node);
        if (result < 0) return -1;
        previous_key = key;
    }
    return 0;
}

static uint32_t ext4_extent_lookup(IBlockDevice* dev, const Ext4Volume* vol,
                                   const uint32_t* extent_root,
                                   uint32_t logical_block) {
    const Ext4ExtentHeader* hdr = (const Ext4ExtentHeader*)extent_root;
    if (rd16(&hdr->eh_magic) != 0xA30A) return 0;

    const void* current_node = extent_root;
    int from_disk = 0;

    while (1) {
        hdr = (const Ext4ExtentHeader*)current_node;
        uint16_t depth = rd16(&hdr->eh_depth);
        uint16_t entries = rd16(&hdr->eh_entries);
        uint16_t maximum = rd16(&hdr->eh_max);
        uint16_t capacity = (uint16_t)(((from_disk ? vol->block_size : 60U)
                                        - sizeof(Ext4ExtentHeader))
                                       / sizeof(Ext4Extent));
        if (rd16(&hdr->eh_magic) != 0xA30A || depth > 5
            || entries > maximum || maximum > capacity) {
            if (from_disk) kfree((void*)current_node);
            return 0;
        }

        if (depth == 0) {
            // Leaf node — walk extents
            const Ext4Extent* ext = (const Ext4Extent*)((const uint8_t*)current_node + 12);
            for (uint16_t i = 0; i < entries; i++) {
                uint32_t ee_block = rd32(&ext[i].ee_block);
                uint16_t ee_len = rd16(&ext[i].ee_len);
                uint32_t ee_start_lo = rd32(&ext[i].ee_start_lo);
                uint16_t ee_start_hi = rd16(&ext[i].ee_start_hi);
                if (ee_start_hi != 0) {
                    if (from_disk) kfree((void*)current_node);
                    return 0;
                }
                uint32_t phys_start = ee_start_lo;

                uint64_t extent_end = (uint64_t)ee_block + ee_len;
                uint64_t physical_end = (uint64_t)phys_start + ee_len;
                if (ee_len == 0 || extent_end > UINT32_MAX
                    || physical_end > vol->total_blocks) {
                    if (from_disk) kfree((void*)current_node);
                    return 0;
                }
                if (logical_block >= ee_block && logical_block < extent_end) {
                    uint32_t result = phys_start + (logical_block - ee_block);
                    if (from_disk) kfree((void*)current_node);
                    return result;
                }
            }
            // Hole or past end
            if (from_disk) kfree((void*)current_node);
            return 0;
        } else {
            // Internal node — find the right index entry
            const Ext4ExtentIdx* idx = (const Ext4ExtentIdx*)((const uint8_t*)current_node + 12);
            uint32_t child_block = 0;
            for (uint16_t i = 0; i < entries; i++) {
                uint32_t ei_block_val = rd32(&idx[i].ei_block);
                if (logical_block >= ei_block_val) {
                    uint32_t leaf_lo = rd32(&idx[i].ei_leaf_lo);
                    uint16_t leaf_hi = rd16(&idx[i].ei_leaf_hi);
                    if (leaf_hi != 0) {
                        if (from_disk) kfree((void*)current_node);
                        return 0;
                    }
                    child_block = leaf_lo;
                } else {
                    break;
                }
            }
            if (from_disk) kfree((void*)current_node);
            if (child_block == 0 || child_block >= vol->total_blocks) return 0;

            // Read child block
            uint8_t* child_buf = (uint8_t*)kmalloc(vol->block_size);
            if (!child_buf) return 0;
            if (ext4_read_block(dev, vol, child_block, child_buf) < 0) {
                kfree(child_buf);
                return 0;
            }
            current_node = child_buf;
            from_disk = 1;
        }
    }
}

// ============================================================================
// htree Hash Functions
// ============================================================================

// TEA (Tiny Encryption Algorithm) hash round
static void dx_tea_transform(uint32_t hash[4]) {
    uint32_t sum = 0;
    for (int i = 0; i < 16; i++) {
        sum += 0x9E3779B9;
        hash[0] += ((hash[1] << 4) + 0xA341316C)
                   ^ (hash[1] + sum)
                   ^ ((hash[1] >> 5) + 0xC8013EA4);
        hash[1] += ((hash[0] << 4) + 0xAD90777D)
                   ^ (hash[0] + sum)
                   ^ ((hash[0] >> 5) + 0x7E95761E);
    }
}

static uint32_t dx_hash_legacy(const char* name, uint32_t len) {
    uint32_t hash0 = 0x12A3F2B5;
    uint32_t hash1 = 0x35A25167;
    while (len--) {
        uint32_t c = (uint8_t)*name++;
        hash0 = (hash0 * 0x1B3) + c;
        hash1 = (hash1 * 0x1B3) + c;
        if (hash0 > 0x7FFFFFFF) hash0 -= 0x7FFFFFFF;
        if (hash1 > 0x7FFFFFFF) hash1 -= 0x7FFFFFFF;
    }
    return hash0 ^ (hash1 << 1);
}

static uint32_t dx_hash_half_md4(const char* name, uint32_t len) {
    uint32_t hash[4] = { 0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476 };
    uint32_t extra = 0;

    // Process 32-bit blocks
    uint32_t i = 0;
    for (; i + 3 < len; i += 4) {
        uint32_t in = (uint8_t)name[i]
                    | ((uint32_t)(uint8_t)name[i + 1] << 8)
                    | ((uint32_t)(uint8_t)name[i + 2] << 16)
                    | ((uint32_t)(uint8_t)name[i + 3] << 24);
        hash[1] += in;
        hash[2] += hash[1];
        hash[3] += hash[2];
        hash[0] += hash[3];
    }

    // Remaining bytes
    if (i < len) {
        uint32_t in = 0;
        uint32_t shift = 0;
        for (; i < len; i++) {
            in |= (uint32_t)(uint8_t)name[i] << shift;
            shift += 8;
        }
        extra = in;
    }

    // TEA transform
    dx_tea_transform(hash);

    // Mix in remaining bytes
    hash[0] += extra;
    dx_tea_transform(hash);

    return hash[0];
}

static uint32_t dx_hash_tea(const char* name, uint32_t len) {
    uint32_t hash[4] = { 0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476 };
    uint32_t extra = 0;

    uint32_t i = 0;
    for (; i + 3 < len; i += 4) {
        uint32_t in = (uint8_t)name[i]
                    | ((uint32_t)(uint8_t)name[i + 1] << 8)
                    | ((uint32_t)(uint8_t)name[i + 2] << 16)
                    | ((uint32_t)(uint8_t)name[i + 3] << 24);
        hash[1] += in;
        hash[2] += hash[1];
        hash[3] += hash[2];
        hash[0] += hash[3];
    }

    if (i < len) {
        uint32_t in = 0;
        uint32_t shift = 0;
        for (; i < len; i++) {
            in |= (uint32_t)(uint8_t)name[i] << shift;
            shift += 8;
        }
        extra = in;
    }

    dx_tea_transform(hash);
    hash[0] += extra;
    dx_tea_transform(hash);

    return hash[0];
}

static uint32_t ext4_dx_hash(const char* name, uint32_t name_len,
                              uint8_t hash_version) {
    switch (hash_version) {
    case DX_HASH_LEGACY:
    case DX_HASH_LEGACY_UNSIGNED:
        return dx_hash_legacy(name, name_len);
    case DX_HASH_HALF_MD4:
    case DX_HASH_HALF_MD4_UNSIGNED:
        return dx_hash_half_md4(name, name_len);
    case DX_HASH_TEA:
    case DX_HASH_TEA_UNSIGNED:
        return dx_hash_tea(name, name_len);
    default:
        return dx_hash_legacy(name, name_len);
    }
}

// ============================================================================
// htree Directory Lookup
// ============================================================================

// Binary search dx_entry array for the given hash.
// Returns the block number of the best-match entry (last entry with hash <= target).
static uint32_t dx_entry_search(const Ext4DxEntry* entries, int count,
                                 uint32_t target_hash) {
    // Linear search for simplicity and correctness — entries are sorted by hash.
    // Entry 0 is the sentinel with hash=0, always matches.
    uint32_t result_block = rd32(&entries[0].block);
    for (int i = 1; i < count; i++) {
        uint32_t h = rd32(&entries[i].hash);
        if (h > target_hash) break;
        result_block = rd32(&entries[i].block);
    }
    return result_block;
}

// Lookup a name in an htree-indexed directory.
// Returns inode number on success, 0 on not found.
static uint32_t ext4_dx_lookup(IBlockDevice* dev, const Ext4Volume* vol,
                                uint32_t dir_inode_num,
                                const char* name, uint32_t name_len) {
    // Read directory inode
    uint8_t* inode_buf = (uint8_t*)kmalloc(256);
    if (!inode_buf) return 0;
    if (ext4_read_inode(dev, vol, dir_inode_num, inode_buf) < 0) {
        kfree(inode_buf);
        return 0;
    }
    const Ext4Inode* dir_inode = (const Ext4Inode*)inode_buf;

    // Read first directory block (contains dx_root)
    uint32_t phys_block = ext4_extent_lookup(dev, vol, dir_inode->i_block, 0);
    if (phys_block == 0) { kfree(inode_buf); return 0; }

    uint8_t* block_buf = (uint8_t*)kmalloc(vol->block_size);
    if (!block_buf) { kfree(inode_buf); return 0; }
    if (ext4_read_block(dev, vol, phys_block, block_buf) < 0) {
        kfree(block_buf);
        kfree(inode_buf);
        return 0;
    }

    // Parse dx_root: skip fake "." and ".." directory entries with full bounds checks
    if (vol->block_size < 24U + sizeof(Ext4DxRootInfo)) {
        kfree(block_buf);
        kfree(inode_buf);
        return 0;
    }
    const Ext4DirEntry* dot = (const Ext4DirEntry*)block_buf;
    uint16_t dot_rec_len = rd16(&dot->rec_len);
    if (dot_rec_len < 12U || (dot_rec_len & 3U) != 0
        || dot_rec_len > vol->block_size - 12U) {
        kfree(block_buf);
        kfree(inode_buf);
        return 0;
    }
    const Ext4DirEntry* dotdot = (const Ext4DirEntry*)(block_buf + dot_rec_len);
    uint16_t dotdot_rec_len = rd16(&dotdot->rec_len);
    uint32_t root_info_off = (uint32_t)dot_rec_len + (uint32_t)dotdot_rec_len;
    if (dotdot_rec_len < 12U || (dotdot_rec_len & 3U) != 0
        || root_info_off > vol->block_size - sizeof(Ext4DxRootInfo)) {
        kfree(block_buf);
        kfree(inode_buf);
        return 0;
    }

    // dx_root_info follows the fake entries
    const Ext4DxRootInfo* root_info =
        (const Ext4DxRootInfo*)(block_buf + root_info_off);

    uint8_t hash_version = root_info->hash_version;
    uint8_t indirect_levels = root_info->indirect_levels;
    if (indirect_levels > DX_MAX_TREE_DEPTH
        || root_info->info_length < sizeof(Ext4DxRootInfo)
        || root_info->info_length > vol->block_size - root_info_off) {
        kfree(block_buf);
        kfree(inode_buf);
        return 0;
    }

    // Compute hash of target name
    uint32_t hash = ext4_dx_hash(name, name_len, hash_version);

    // dx_entry array starts after root_info
    uint32_t entries_offset = root_info_off + root_info->info_length;
    const Ext4DxEntry* entries =
        (const Ext4DxEntry*)(block_buf + entries_offset);
    int entry_count = (int)((vol->block_size - entries_offset) / sizeof(Ext4DxEntry));
    if (entry_count <= 0) {
        kfree(block_buf);
        kfree(inode_buf);
        return 0;
    }

    // Traverse the tree
    uint32_t next_block = dx_entry_search(entries, entry_count, hash);

    uint8_t* node_buf = (uint8_t*)kmalloc(vol->block_size);
    if (!node_buf) {
        kfree(block_buf);
        kfree(inode_buf);
        return 0;
    }

    for (int level = 0; level <= indirect_levels; level++) {
        if (next_block == 0 || next_block >= vol->total_blocks
            || ext4_read_block(dev, vol, next_block, node_buf) < 0) {
            kfree(node_buf);
            kfree(block_buf);
            kfree(inode_buf);
            return 0;
        }

        if (level < indirect_levels) {
            // Interior node: parse dx_node_info + entries
            const Ext4DxNodeInfo* node_info = (const Ext4DxNodeInfo*)node_buf;
            if (node_info->info_length < sizeof(Ext4DxNodeInfo)
                || node_info->info_length > vol->block_size) {
                kfree(node_buf);
                kfree(block_buf);
                kfree(inode_buf);
                return 0;
            }
            const Ext4DxEntry* node_entries =
                (const Ext4DxEntry*)(node_buf + node_info->info_length);
            int node_entry_count =
                (int)((vol->block_size - node_info->info_length) / sizeof(Ext4DxEntry));
            if (node_entry_count <= 0) {
                kfree(node_buf);
                kfree(block_buf);
                kfree(inode_buf);
                return 0;
            }
            next_block = dx_entry_search(node_entries, node_entry_count, hash);
        } else {
            // Leaf block: linear scan of directory entries
            uint32_t offset = 0;
            while (offset < vol->block_size) {
                if (vol->block_size - offset < sizeof(Ext4DirEntry)) break;
                const Ext4DirEntry* de = (const Ext4DirEntry*)(node_buf + offset);
                uint16_t rec_len = rd16(&de->rec_len);
                if (rec_len < sizeof(Ext4DirEntry) || (rec_len & 3U) != 0
                    || rec_len > vol->block_size - offset
                    || de->name_len > rec_len - sizeof(Ext4DirEntry)) {
                    break;
                }

                uint32_t ino = rd32(&de->inode);
                uint8_t nlen = de->name_len;

                if (ino != 0 && ino <= vol->total_inodes && nlen == name_len) {
                    // Compare names
                    int match = 1;
                    for (uint32_t i = 0; i < nlen; i++) {
                        if (de->name[i] != name[i]) { match = 0; break; }
                    }
                    if (match) {
                        uint32_t result = ino;
                        kfree(node_buf);
                        kfree(block_buf);
                        kfree(inode_buf);
                        return result;
                    }
                }
                offset += rec_len;
            }
        }
    }

    kfree(node_buf);
    kfree(block_buf);
    kfree(inode_buf);
    return 0;
}

// ============================================================================
// Directory Scanning
// ============================================================================

typedef int (*ext4_dir_walk_fn)(const Ext4DirEntryParsed* entry, void* ctx);

static int ext4_walk_directory(IBlockDevice* dev, const Ext4Volume* vol,
                              uint32_t dir_inode_num,
                              ext4_dir_walk_fn cb, void* ctx) {
    uint8_t* inode_buf = (uint8_t*)kmalloc(256);
    if (!inode_buf) return -1;
    if (ext4_read_inode(dev, vol, dir_inode_num, inode_buf) < 0) {
        kfree(inode_buf);
        return -1;
    }

    const Ext4Inode* inode = (const Ext4Inode*)inode_buf;
    if (ext4_validate_extent_node(dev, vol, inode->i_block,
                                 sizeof(inode->i_block),
                                 rd16((const uint8_t*)inode->i_block + 6)) < 0) {
        kfree(inode_buf);
        return -1;
    }
    uint32_t dir_size = rd32(&inode->i_size_lo);
    if (dir_size == 0) { kfree(inode_buf); return -1; }

    uint32_t blocks_count = (dir_size + vol->block_size - 1) / vol->block_size;

    uint8_t* block_buf = (uint8_t*)kmalloc(vol->block_size);
    if (!block_buf) { kfree(inode_buf); return -1; }

    uint32_t pos = 0;
    for (uint32_t lb = 0; lb < blocks_count; lb++) {
        uint32_t phys_block = ext4_extent_lookup(dev, vol, inode->i_block, lb);
        if (phys_block == 0) {
            pos += vol->block_size;
            continue;
        }
        if (ext4_read_block(dev, vol, phys_block, block_buf) < 0) {
            kfree(block_buf);
            kfree(inode_buf);
            return -1;
        }

        uint32_t offset = 0;
        while (offset < vol->block_size && pos + offset < dir_size) {
            if (vol->block_size - offset < sizeof(Ext4DirEntry)) {
                kfree(block_buf);
                kfree(inode_buf);
                return -1;
            }
            const Ext4DirEntry* raw = (const Ext4DirEntry*)(block_buf + offset);
            uint16_t rec_len = rd16(&raw->rec_len);
            if (rec_len < sizeof(Ext4DirEntry) || (rec_len & 3U) != 0
                || rec_len > vol->block_size - offset
                || raw->name_len > rec_len - sizeof(Ext4DirEntry)) {
                kfree(block_buf);
                kfree(inode_buf);
                return -1;
            }

            uint32_t ino = rd32(&raw->inode);
            uint8_t name_len = raw->name_len;
            if (ino > vol->total_inodes) {
                kfree(block_buf);
                kfree(inode_buf);
                return -1;
            }

            if (ino != 0 && name_len > 0) {
                // Skip . and ..
                int skip = 0;
                if (name_len == 1 && raw->name[0] == '.') skip = 1;
                if (name_len == 2 && raw->name[0] == '.' && raw->name[1] == '.') skip = 1;

                if (!skip) {
                    Ext4DirEntryParsed parsed;
                    parsed.inode_number = ino;
                    parsed.file_type = raw->file_type;

                    uint32_t copy_len = name_len < 255 ? name_len : 255;
                    for (uint32_t i = 0; i < copy_len; i++)
                        parsed.name[i] = raw->name[i];
                    parsed.name[copy_len] = '\0';

                    // Read child inode for file size and metadata
                    uint8_t child_buf[256];
                    if (ext4_read_inode(dev, vol, ino, child_buf) == 0) {
                        const Ext4Inode* child = (const Ext4Inode*)child_buf;
                        parsed.file_size = ((uint64_t)rd32(&child->i_size_high) << 32)
                                         | rd32(&child->i_size_lo);
                        parsed.mode = rd16(&child->i_mode);
                        parsed.uid = rd16(&child->i_uid);
                        parsed.gid = rd16(&child->i_gid);
                    } else {
                        parsed.file_size = 0;
                        parsed.mode = 0;
                        parsed.uid = 0;
                        parsed.gid = 0;
                    }

                    if (cb(&parsed, ctx) == 0) {
                        kfree(block_buf);
                        kfree(inode_buf);
                        return 0;
                    }
                }
            }
            offset += rec_len;
        }
        pos += vol->block_size;
    }

    kfree(block_buf);
    kfree(inode_buf);
    return -1;
}

// ============================================================================
// Symlink Reading
// ============================================================================

// Read the target path of a symlink inode.
// Fast symlinks (i_blocks_lo == 0) store the target in the i_block area (<=60 bytes).
// Slow symlinks store data blocks via the extent tree.
// Returns a kmalloc'd null-terminated string that the caller must free, or NULL.
static char* ext4_read_symlink(IBlockDevice* dev, const Ext4Volume* vol,
                                uint32_t inode_num) {
    uint8_t* inode_buf = (uint8_t*)kmalloc(256);
    if (!inode_buf) return NULL;
    if (ext4_read_inode(dev, vol, inode_num, inode_buf) < 0) {
        kfree(inode_buf);
        return NULL;
    }

    const Ext4Inode* inode = (const Ext4Inode*)inode_buf;
    uint32_t size = rd32(&inode->i_size_lo);
    uint32_t blocks_lo = rd32(&inode->i_blocks_lo);

    if (size == 0 || size > 4096
        || (blocks_lo == 0 && size > sizeof(inode->i_block))) {
        kfree(inode_buf);
        return NULL;
    }

    char* target = (char*)kmalloc(size + 1);
    if (!target) {
        kfree(inode_buf);
        return NULL;
    }

    if (blocks_lo == 0) {
        // Fast symlink: target stored directly in i_block area (60 bytes max)
        const uint8_t* inline_data = (const uint8_t*)inode->i_block;
        for (uint32_t i = 0; i < size; i++) {
            target[i] = (char)inline_data[i];
        }
    } else {
        // Slow symlink: read data blocks via extent tree
        uint32_t bytes_left = size;
        uint32_t logical_block = 0;
        uint32_t offset = 0;

        uint8_t* block_buf = (uint8_t*)kmalloc(vol->block_size);
        if (!block_buf) {
            kfree(target);
            kfree(inode_buf);
            return NULL;
        }

        while (bytes_left > 0) {
            uint32_t phys = ext4_extent_lookup(dev, vol, inode->i_block, logical_block);
            if (phys == 0) break;
            if (ext4_read_block(dev, vol, phys, block_buf) < 0) break;

            uint32_t chunk = bytes_left;
            if (chunk > vol->block_size) chunk = vol->block_size;
            for (uint32_t i = 0; i < chunk; i++) {
                target[offset + i] = (char)block_buf[i];
            }
            offset += chunk;
            bytes_left -= chunk;
            logical_block++;
        }
        kfree(block_buf);
    }

    target[size] = '\0';
    kfree(inode_buf);
    return target;
}

// ============================================================================
// Path Resolution
// ============================================================================

typedef struct {
    const char* target;
    Ext4DirEntryParsed result;
    int found;
} FindByNameCtx;

static int find_by_name_cb(const Ext4DirEntryParsed* entry, void* ctx) {
    FindByNameCtx* fctx = (FindByNameCtx*)ctx;
    const char* a = entry->name;
    const char* b = fctx->target;
    while (*a && *b) {
        if (*a != *b) return -1;
        a++;
        b++;
    }
    if (*a == '\0' && *b == '\0') {
        fctx->result = *entry;
        fctx->found = 1;
        return 0;  // match found, stop walking
    }
    return -1;  // not this entry, continue
}

// Forward declaration for recursive symlink resolution
static int ext4_resolve_path(IBlockDevice* dev, const Ext4Volume* vol,
                              const char* path, Ext4DirEntryParsed* result,
                              int depth);

static int ext4_resolve_path(IBlockDevice* dev, const Ext4Volume* vol,
                              const char* path, Ext4DirEntryParsed* result,
                              int depth) {
    if (depth > SYMLINK_MAX_DEPTH) return -1;

    uint32_t dir_inode = 2;  // ext4 root inode is always 2

    while (*path == '/') path++;
    if (*path == '\0') return -1;

    while (*path) {
        const char* start = path;
        size_t comp_len = 0;
        while (*path && *path != '/') { comp_len++; path++; }

        char component[256];
        if (comp_len > 255) return -1;
        for (size_t i = 0; i < comp_len; i++) component[i] = start[i];
        component[comp_len] = '\0';

        while (*path == '/') path++;

        FindByNameCtx fctx;
        for (size_t i = 0; i < sizeof(FindByNameCtx); i++)
            ((uint8_t*)&fctx)[i] = 0;
        fctx.target = component;

        // Try htree lookup if the directory is indexed
        int htree_ok = 0;
        {
            uint8_t dir_ibuf[256];
            if (ext4_read_inode(dev, vol, dir_inode, dir_ibuf) == 0) {
                const Ext4Inode* di = (const Ext4Inode*)dir_ibuf;
                if (rd32(&di->i_flags) & EXT4_INDEX_FL) {
                    uint32_t found_ino = ext4_dx_lookup(dev, vol, dir_inode,
                                                         component, (uint32_t)comp_len);
                    if (found_ino > 0) {
                        // Read the found inode for metadata
                        uint8_t child_buf[256];
                        if (ext4_read_inode(dev, vol, found_ino, child_buf) == 0) {
                            const Ext4Inode* child = (const Ext4Inode*)child_buf;
                            fctx.result.inode_number = found_ino;
                            fctx.result.file_size = ((uint64_t)rd32(&child->i_size_high) << 32)
                                                   | rd32(&child->i_size_lo);
                            fctx.result.mode = rd16(&child->i_mode);
                            fctx.result.uid = rd16(&child->i_uid);
                            fctx.result.gid = rd16(&child->i_gid);

                            // Derive file type from inode mode
                            uint16_t type = rd16(&child->i_mode) & S_IFMT;
                            if (type == S_IFDIR)       fctx.result.file_type = EXT4_FT_DIR;
                            else if (type == S_IFLNK)  fctx.result.file_type = EXT4_FT_SYMLINK;
                            else                       fctx.result.file_type = EXT4_FT_REG_FILE;

                            for (size_t i = 0; i < comp_len && i < 255; i++)
                                fctx.result.name[i] = component[i];
                            fctx.result.name[comp_len] = '\0';
                            fctx.found = 1;
                            htree_ok = 1;
                        }
                    }
                }
            }
        }

        // Fall back to linear scan if htree was not available or lookup failed
        if (!htree_ok) {
            if (ext4_walk_directory(dev, vol, dir_inode, find_by_name_cb, &fctx) < 0)
                return -1;
        }

        // Handle symlink at intermediate or final component
        if (fctx.result.file_type == EXT4_FT_SYMLINK) {
            char* target = ext4_read_symlink(dev, vol, fctx.result.inode_number);
            if (!target) return -1;

            // Build combined path: symlink target + remaining path
            size_t tlen = 0;
            while (target[tlen]) tlen++;
            size_t rlen = 0;
            const char* remaining = path;
            while (remaining[rlen]) rlen++;

            char* combined = (char*)kmalloc(tlen + 1 + rlen + 1);
            if (!combined) {
                kfree(target);
                return -1;
            }

            for (size_t i = 0; i < tlen; i++) combined[i] = target[i];
            if (rlen > 0) {
                combined[tlen] = '/';
                for (size_t i = 0; i < rlen; i++) combined[tlen + 1 + i] = remaining[i];
                combined[tlen + 1 + rlen] = '\0';
            } else {
                combined[tlen] = '\0';
            }
            kfree(target);

            // If target is absolute, restart from root; otherwise resolve relative
            int rc = ext4_resolve_path(dev, vol, combined, result, depth + 1);
            kfree(combined);
            return rc;
        }

        if (*path == '\0') {
            *result = fctx.result;
            return 0;
        }

        // Intermediate — must be a directory
        if (fctx.result.file_type != EXT4_FT_DIR) return -1;
        dir_inode = fctx.result.inode_number;
    }
    return -1;
}

// ============================================================================
// LIST callback
// ============================================================================

typedef struct {
    char*  buffer;
    size_t buf_size;
    size_t written;
} ListDirCtx;

static int list_dir_cb(const Ext4DirEntryParsed* entry, void* ctx) {
    ListDirCtx* lctx = (ListDirCtx*)ctx;

    // Format permission string: type + rwxrwxrwx
    char perm[11];
    {
        uint16_t m = entry->mode;
        // File type character
        uint16_t type = m & S_IFMT;
        if (type == S_IFDIR)       perm[0] = 'd';
        else if (type == S_IFLNK)  perm[0] = 'l';
        else                       perm[0] = '-';
        // Owner
        perm[1] = (m & S_IRUSR) ? 'r' : '-';
        perm[2] = (m & S_IWUSR) ? 'w' : '-';
        perm[3] = (m & S_IXUSR) ? 'x' : '-';
        // Group (shift by 3)
        perm[4] = (m & 0x0020) ? 'r' : '-';
        perm[5] = (m & 0x0010) ? 'w' : '-';
        perm[6] = (m & 0x0008) ? 'x' : '-';
        // Other (shift by 6)
        perm[7] = (m & 0x0004) ? 'r' : '-';
        perm[8] = (m & 0x0002) ? 'w' : '-';
        perm[9] = (m & 0x0001) ? 'x' : '-';
        perm[10] = '\0';
    }

    size_t remaining = lctx->buf_size - lctx->written;

    // Calculate entry length: perm + space + name + type_suffix + newline
    size_t name_len = 0;
    while (entry->name[name_len]) name_len++;
    const char* suffix = "";
    if (entry->file_type == EXT4_FT_DIR) suffix = "/";
    else if (entry->file_type == EXT4_FT_SYMLINK) suffix = "@";

    size_t suffix_len = 0;
    while (suffix[suffix_len]) suffix_len++;
    // 11 (perm) + 1 (space) + name_len + suffix_len + 1 (newline)
    size_t entry_len = 11 + 1 + name_len + suffix_len + 1;

    if (entry_len >= remaining) return -1;  // out of space

    // Write permission string
    for (int i = 0; i < 10; i++) lctx->buffer[lctx->written++] = perm[i];
    lctx->buffer[lctx->written++] = ' ';

    // Write name
    for (size_t i = 0; i < name_len; i++)
        lctx->buffer[lctx->written++] = entry->name[i];

    // Write type suffix
    for (size_t i = 0; i < suffix_len; i++)
        lctx->buffer[lctx->written++] = suffix[i];

    // Write newline
    lctx->buffer[lctx->written++] = '\n';

    return -1;  // continue walking
}

// ============================================================================
// File Operations
// ============================================================================

static int ext4_file_read_internal(Ext4File* f, char* buffer, uint32_t size) {
    if (f->position >= f->file_size) return 0;

    uint64_t remaining = f->file_size - f->position;
    if (remaining > size) remaining = size;

    uint8_t* dst = (uint8_t*)buffer;
    uint32_t bytes_left = remaining;
    uint32_t logical_block = (uint32_t)(f->position / f->volume->block_size);
    uint32_t offset_in_block = (uint32_t)(f->position % f->volume->block_size);

    uint8_t* block_buf = (uint8_t*)kmalloc(f->volume->block_size);
    if (!block_buf) return 0;

    while (bytes_left > 0) {
        uint32_t phys = ext4_extent_lookup(f->dev, f->volume,
                                           f->extent_root, logical_block);
        uint32_t available = f->volume->block_size - offset_in_block;
        uint32_t copy = (bytes_left < available) ? bytes_left : available;

        if (phys == 0) {
            // Hole — zero-fill
            for (uint32_t i = 0; i < copy; i++) dst[i] = 0;
        } else {
            if (ext4_read_block(f->dev, f->volume, phys, block_buf) < 0) break;
            for (uint32_t i = 0; i < copy; i++)
                dst[i] = block_buf[offset_in_block + i];
        }

        dst += copy;
        bytes_left -= copy;
        offset_in_block = 0;
        logical_block++;
    }

    kfree(block_buf);
    uint32_t read = remaining - bytes_left;
    f->position += read;
    return (int)read;
}

static void ext4_file_destroy(NevaObject* self) {
    kfree(self);
}

static uint64_t ext4_file_rpc(NevaObject* self, const NevaMessage* msg) {
    Ext4File* f = (Ext4File*)self;

    if (msg->method == FILE_RPC_READ) {
        uint32_t size = (uint32_t)msg->arg1;
        if (size == 0) size = 128;
        if (msg->caller) {
            if (size > FILE_RPC_IO_MAX) size = FILE_RPC_IO_MAX;
            if (!rpc_range_accessible(msg, (uintptr_t)msg->arg0, size, 1)) {
                return (uint64_t)-1;
            }
            char* data = (char*)kmalloc(FILE_RPC_IO_MAX);
            if (!data) return (uint64_t)-1;
            int read = ext4_file_read_internal(f, data, size);
            if (read < 0
                || copy_to_rpc(msg, (uintptr_t)msg->arg0, data, (size_t)read) < 0) {
                kfree(data);
                return (uint64_t)-1;
            }
            kfree(data);
            return (uint64_t)read;
        }
        char* buf = (char*)msg->arg0;
        if (!buf) return 0;
        return (uint64_t)ext4_file_read_internal(f, buf, size);
    }
    if (msg->method == FILE_RPC_CLOSE) {
        return 0;
    }
    if (msg->method == FILE_RPC_SIZE) {
        return f->file_size;
    }
    if (msg->method == FILE_RPC_SEEK) {
        uint64_t pos = msg->arg0;
        if (pos > f->file_size) pos = f->file_size;
        f->position = pos;
        return pos;
    }
    return (uint64_t)-1;
}

static const IFileVTable ext4_file_vtable = {
    .base_vtable = { .rpc = ext4_file_rpc, .get_type = NULL,
                     .destroy = ext4_file_destroy },
    .read  = NULL,
    .write = NULL,
};

// ============================================================================
// Volume Operations (IVfs)
// ============================================================================

static uint64_t ext4_volume_rpc_trusted(NevaObject* self, const NevaMessage* msg) {
    Ext4Volume* vol = (Ext4Volume*)self;

    if (msg->method == VFS_RPC_OPEN || msg->method == VFS_RPC_OPEN_EXEC) {
        const char* path = (const char*)msg->arg0;

        Ext4DirEntryParsed entry;
        if (ext4_resolve_path(vol->dev, vol, path, &entry, 0) < 0) return 0;

        // Symlinks are resolved by ext4_resolve_path — we only open regular files
        if (entry.file_type != EXT4_FT_REG_FILE) return 0;

        int access = EXT4_ACCESS_READ;
        if (msg->method == VFS_RPC_OPEN_EXEC) access |= EXT4_ACCESS_EXEC;
        if (!ext4_entry_accessible_by_caller(&entry, access)) {
            return (uint64_t)-1;
        }

        // Read the target inode to get extent root
        uint8_t inode_buf[256];
        if (ext4_read_inode(vol->dev, vol, entry.inode_number, inode_buf) < 0) return 0;
        const Ext4Inode* inode = (const Ext4Inode*)inode_buf;
        uint16_t extent_depth = rd16((const uint8_t*)inode->i_block + 6);
        if (ext4_validate_extent_node(vol->dev, vol, inode->i_block,
                                     sizeof(inode->i_block), extent_depth) < 0) {
            return 0;
        }

        // Allocate file object
        Ext4File* f = (Ext4File*)kmalloc(sizeof(Ext4File));
        if (!f) return 0;
        for (size_t i = 0; i < sizeof(Ext4File); i++) ((uint8_t*)f)[i] = 0;

        object_init_typed(&f->interface.base,
                          (const INevaObjectVTable*)&ext4_file_vtable,
                          NEVA_OBJECT_FILE);
        f->dev = vol->dev;
        f->volume = vol;
        f->file_size = entry.file_size;
        f->position = 0;
        for (int i = 0; i < 15; i++)
            f->extent_root[i] = rd32(&inode->i_block[i]);

        return handle_register_owned(&f->interface.base);
    }

    if (msg->method == VFS_RPC_LIST) {
        char* buf = (char*)msg->arg0;
        size_t buf_size = (size_t)msg->arg1;
        if (!buf || buf_size == 0) return 0;

        uint32_t dir_inode = 2;
        const char* path = (const char*)msg->arg2;
        if (path) {
            const char* p = path;
            while (*p == '/') p++;
            if (*p != '\0') {
                Ext4DirEntryParsed entry;
                if (ext4_resolve_path(vol->dev, vol, path, &entry, 0) < 0
                    || entry.file_type != EXT4_FT_DIR) {
                    return (uint64_t)-1;
                }
                dir_inode = entry.inode_number;
            }
        }

        ListDirCtx ctx = { .buffer = buf, .buf_size = buf_size, .written = 0 };
        ext4_walk_directory(vol->dev, vol, dir_inode, list_dir_cb, &ctx);

        if (ctx.written < ctx.buf_size) {
            ctx.buffer[ctx.written] = '\0';
        } else {
            ctx.buffer[ctx.buf_size - 1] = '\0';
        }
        return ctx.written;
    }

    return 0;
}

static uint64_t ext4_volume_rpc(NevaObject* self, const NevaMessage* msg) {
    return vfs_dispatch_with_user_copy(self, msg, ext4_volume_rpc_trusted);
}

static const IVfsVTable ext4_volume_vtable = {
    .base_vtable = { .rpc = ext4_volume_rpc, .get_type = NULL, .destroy = NULL },
    .open = NULL,
};

// ============================================================================
// Mount
// ============================================================================

IVfs* ext4_mount(IBlockDevice* block_dev) {
    if (!block_dev) return NULL;

    const IBlockDeviceVTable* block_vtable = blk_vt(block_dev);
    uint64_t device_sectors = block_vtable->get_size(block_dev);
    if (device_sectors < 4) return NULL;

    // Superblock is always at byte offset 1024 = sectors 2-3
    uint8_t sb_buf[1024];
    if (block_vtable->read(block_dev, 2, sb_buf, 2) != 2) return NULL;

    Ext4Geometry geometry;
    if (ext4_parse_superblock(sb_buf, sizeof(sb_buf), device_sectors,
                              &geometry) < 0) return NULL;

    // Allocate volume
    Ext4Volume* vol = (Ext4Volume*)kmalloc(sizeof(Ext4Volume));
    if (!vol) return NULL;
    for (size_t i = 0; i < sizeof(Ext4Volume); i++) ((uint8_t*)vol)[i] = 0;

    object_init_typed(&vol->interface.base,
                      (const INevaObjectVTable*)&ext4_volume_vtable,
                      NEVA_OBJECT_VFS);
    vol->dev = block_dev;
    vol->block_size = geometry.block_size;
    vol->sectors_per_block = geometry.sectors_per_block;
    vol->inodes_per_group = geometry.inodes_per_group;
    vol->blocks_per_group = geometry.blocks_per_group;
    vol->inode_size = geometry.inode_size;
    vol->first_data_block = geometry.first_data_block;
    vol->num_block_groups = geometry.num_groups;
    vol->total_blocks = geometry.blocks_count;
    vol->total_inodes = geometry.inodes_count;

    uint32_t block_size = geometry.block_size;
    uint32_t blocks_per_group = geometry.blocks_per_group;
    uint32_t inodes_per_group = geometry.inodes_per_group;
    uint32_t blocks_count = geometry.blocks_count;
    uint16_t inode_size = geometry.inode_size;
    uint32_t first_data_block = geometry.first_data_block;
    uint32_t num_groups = geometry.num_groups;

    // Cache block group descriptor table
    size_t bgdt_bytes = (size_t)num_groups * sizeof(Ext4BlockGroupDescriptor);
    vol->bgdt = (Ext4BlockGroupDescriptor*)kmalloc(bgdt_bytes);
    if (!vol->bgdt) {
        kfree(vol);
        return NULL;
    }
    for (size_t i = 0; i < bgdt_bytes; i++) ((uint8_t*)vol->bgdt)[i] = 0;

    // Read BGD blocks (start at block first_data_block + 1)
    uint32_t bgdt_start_block = first_data_block + 1;
    size_t bgd_blocks = (bgdt_bytes + block_size - 1) / block_size;
    uint8_t* bgdt_buf = (uint8_t*)kmalloc(block_size);
    if (!bgdt_buf) {
        kfree(vol->bgdt);
        kfree(vol);
        return NULL;
    }

    size_t copied = 0;
    for (size_t b = 0; b < bgd_blocks && copied < bgdt_bytes; b++) {
        if (ext4_read_block(block_dev, vol, bgdt_start_block + (uint32_t)b,
                            bgdt_buf) < 0) {
            kfree(bgdt_buf);
            kfree(vol->bgdt);
            kfree(vol);
            return NULL;
        }
        size_t chunk = bgdt_bytes - copied;
        if (chunk > block_size) chunk = block_size;
        uint8_t* dst = (uint8_t*)vol->bgdt + copied;
        for (size_t i = 0; i < chunk; i++) dst[i] = bgdt_buf[i];
        copied += chunk;
    }
    kfree(bgdt_buf);

    uint32_t inode_table_blocks =
        (inodes_per_group * inode_size + block_size - 1) / block_size;
    for (uint32_t group = 0; group < num_groups; group++) {
        uint32_t table = rd32(&vol->bgdt[group].bg_inode_table_lo);
        uint64_t group_start = (uint64_t)group * blocks_per_group;
        uint64_t group_end = group_start + blocks_per_group;
        if (group_end > blocks_count) group_end = blocks_count;
        if (table < group_start || (uint64_t)table + inode_table_blocks > group_end) {
            kfree(vol->bgdt);
            kfree(vol);
            return NULL;
        }
    }

    uint8_t root_buffer[256];
    if (ext4_read_inode(block_dev, vol, 2, root_buffer) < 0) {
        kfree(vol->bgdt);
        kfree(vol);
        return NULL;
    }
    const Ext4Inode* root = (const Ext4Inode*)root_buffer;
    if ((rd16(&root->i_mode) & S_IFMT) != S_IFDIR
        || rd16(&root->i_links_count) == 0
        || ext4_validate_extent_node(block_dev, vol, root->i_block,
                                    sizeof(root->i_block),
                                    rd16((const uint8_t*)root->i_block + 6)) < 0) {
        kfree(vol->bgdt);
        kfree(vol);
        return NULL;
    }

    LOG_INFO_U("ext4: block_size=", block_size);
    LOG_INFO_U("ext4: groups=", num_groups);
    LOG_INFO_U("ext4: inodes_per_group=", inodes_per_group);

    return &vol->interface;
}
