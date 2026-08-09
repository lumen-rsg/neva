//
// Length-aware filesystem geometry parsers shared by mounts and host fuzzers.
//

#include "fs_format.h"
#include "block.h"
#include "nevfs.h"

#include <stddef.h>
#include <stdint.h>

#define EXT4_FEATURE_INCOMPAT_EXTENTS       0x0040U
#define EXT4_FEATURE_INCOMPAT_FILETYPE      0x0002U
#define EXT4_FEATURE_COMPAT_DIR_INDEX       0x0020U
#define EXT4_FEATURE_RO_COMPAT_SPARSE_SUPER 0x0001U
#define EXT4_FEATURE_RO_COMPAT_LARGE_FILE   0x0002U

static uint16_t read_le16(const uint8_t* data) {
    return (uint16_t)((uint16_t)data[0] | (uint16_t)data[1] << 8);
}

static uint32_t read_le32(const uint8_t* data) {
    return (uint32_t)data[0] | (uint32_t)data[1] << 8
        | (uint32_t)data[2] << 16 | (uint32_t)data[3] << 24;
}

int fat32_parse_boot_sector(const void* data, size_t size,
                            uint64_t device_sectors, Fat32Geometry* geometry) {
    if (!data || !geometry || size < BLOCK_SIZE
        || device_sectors < FAT32_NEVA_JOURNAL_START
                             + FAT32_NEVA_JOURNAL_SECTORS) {
        return -1;
    }
    const uint8_t* bytes = data;
    uint32_t reserved = read_le16(bytes + 14);
    uint32_t fat_size = read_le32(bytes + 36);
    uint32_t total_sectors = read_le32(bytes + 32);
    uint32_t sectors_per_cluster = bytes[13];
    uint32_t fat_count = bytes[16];
    uint64_t fat_sectors = (uint64_t)fat_count * fat_size;
    uint64_t data_start = (uint64_t)reserved + fat_sectors;

    if (bytes[82] != 'F' || bytes[83] != 'A' || bytes[84] != 'T'
        || bytes[85] != '3' || bytes[86] != '2'
        || read_le16(bytes + 510) != 0xAA55
        || read_le16(bytes + 11) != BLOCK_SIZE
        || sectors_per_cluster == 0
        || sectors_per_cluster > BLOCK_RPC_MAX_SECTORS
        || (sectors_per_cluster & (sectors_per_cluster - 1)) != 0
        || reserved < FAT32_NEVA_JOURNAL_START + FAT32_NEVA_JOURNAL_SECTORS
        || fat_count == 0 || fat_count > 2
        || fat_size == 0 || total_sectors == 0
        || total_sectors > device_sectors || data_start >= total_sectors
        || read_le16(bytes + 17) != 0 || read_le16(bytes + 19) != 0
        || read_le16(bytes + 22) != 0 || read_le16(bytes + 42) != 0) {
        return -1;
    }

    uint64_t total_clusters = (total_sectors - data_start) / sectors_per_cluster;
    uint64_t fat_entries = ((uint64_t)fat_size * BLOCK_SIZE) / sizeof(uint32_t);
    uint32_t root_cluster = read_le32(bytes + 44);
    if (total_clusters == 0 || total_clusters > UINT32_MAX - 2
        || fat_entries < total_clusters + 2
        || root_cluster < 2 || root_cluster >= total_clusters + 2) {
        return -1;
    }

    *geometry = (Fat32Geometry){
        .sectors_per_cluster = sectors_per_cluster,
        .fat_start_sector = reserved,
        .data_start_sector = (uint32_t)data_start,
        .total_clusters = (uint32_t)total_clusters,
        .root_cluster = root_cluster,
    };
    return 0;
}

int ext4_parse_superblock(const void* data, size_t size,
                          uint64_t device_sectors, Ext4Geometry* geometry) {
    if (!data || !geometry || size < 128 || device_sectors < 4) return -1;
    const uint8_t* bytes = data;
    uint32_t compat = read_le32(bytes + 92);
    uint32_t incompat = read_le32(bytes + 96);
    uint32_t ro_compat = read_le32(bytes + 100);
    if (read_le16(bytes + 56) != 0xEF53
        || !(incompat & EXT4_FEATURE_INCOMPAT_EXTENTS)
        || (incompat & ~(EXT4_FEATURE_INCOMPAT_EXTENTS
                         | EXT4_FEATURE_INCOMPAT_FILETYPE)) != 0
        || (compat & ~EXT4_FEATURE_COMPAT_DIR_INDEX) != 0
        || (ro_compat & ~(EXT4_FEATURE_RO_COMPAT_SPARSE_SUPER
                          | EXT4_FEATURE_RO_COMPAT_LARGE_FILE)) != 0) {
        return -1;
    }

    uint32_t log_block_size = read_le32(bytes + 24);
    if (log_block_size > 2) return -1;
    uint32_t block_size = 1024U << log_block_size;
    uint32_t blocks_per_group = read_le32(bytes + 32);
    uint32_t inodes_per_group = read_le32(bytes + 40);
    uint32_t blocks_count = read_le32(bytes + 4);
    uint32_t inodes_count = read_le32(bytes);
    uint16_t inode_size = read_le16(bytes + 88);
    uint32_t first_data_block = read_le32(bytes + 20);
    uint32_t sectors_per_block = block_size / BLOCK_SIZE;
    if (blocks_count == 0 || inodes_count < 2
        || blocks_per_group == 0 || inodes_per_group == 0
        || blocks_per_group > block_size * 8U
        || inodes_per_group > block_size * 8U
        || inode_size < 128 || inode_size > block_size
        || (inode_size & (inode_size - 1U)) != 0
        || first_data_block != (block_size == 1024 ? 1U : 0U)
        || read_le16(bytes + 58) != 1
        || (uint64_t)blocks_count * sectors_per_block > device_sectors) {
        return -1;
    }

    uint32_t num_groups = (uint32_t)(((uint64_t)blocks_count
                                      + blocks_per_group - 1)
                                     / blocks_per_group);
    if (num_groups == 0
        || (uint64_t)num_groups * inodes_per_group < inodes_count
        || (uint64_t)(num_groups - 1) * inodes_per_group >= inodes_count) {
        return -1;
    }
    *geometry = (Ext4Geometry){
        .block_size = block_size,
        .sectors_per_block = sectors_per_block,
        .blocks_per_group = blocks_per_group,
        .inodes_per_group = inodes_per_group,
        .blocks_count = blocks_count,
        .inodes_count = inodes_count,
        .first_data_block = first_data_block,
        .num_groups = num_groups,
        .inode_size = inode_size,
    };
    return 0;
}

int nevfs_parse_superblock(const void* data, size_t size,
                           uint64_t device_sectors, NevfsGeometry* geometry) {
    if (!data || !geometry || size < sizeof(NevfsSuperblock)) return -1;
    const uint8_t* bytes = data;
    uint32_t block_size = read_le32(bytes + 8);
    uint32_t blocks_count = read_le32(bytes + 12);
    uint32_t inodes_count = read_le32(bytes + 16);
    uint32_t blocks_per_group = read_le32(bytes + 32);
    uint32_t inodes_per_group = read_le32(bytes + 36);
    uint32_t inode_size = read_le32(bytes + 40);
    uint32_t first_data_block = read_le32(bytes + 28);
    if (read_le32(bytes) != NEVFS_MAGIC
        || read_le32(bytes + 4) != NEVFS_VERSION
        || block_size != NEVFS_BLOCK_SIZE || blocks_count == 0
        || (uint64_t)blocks_count * (NEVFS_BLOCK_SIZE / BLOCK_SIZE) > device_sectors
        || blocks_per_group == 0 || blocks_per_group > NEVFS_BLOCK_SIZE * 8U
        || inodes_per_group == 0 || inodes_per_group > NEVFS_BLOCK_SIZE * 8U
        || inode_size != sizeof(NevfsInode) || inodes_count == 0
        || read_le32(bytes + 20) > blocks_count
        || read_le32(bytes + 24) > inodes_count
        || first_data_block >= blocks_count) {
        return -1;
    }

    uint32_t usable_blocks = blocks_count - first_data_block;
    uint32_t num_groups = (uint32_t)(((uint64_t)usable_blocks
                                      + blocks_per_group - 1)
                                     / blocks_per_group);
    if (num_groups == 0
        || (uint64_t)num_groups * inodes_per_group != inodes_count) {
        return -1;
    }
    uint64_t gdt_bytes = (uint64_t)num_groups * sizeof(NevfsGroupDesc);
    uint32_t gdt_blocks = (uint32_t)((gdt_bytes + NEVFS_BLOCK_SIZE - 1)
                                     / NEVFS_BLOCK_SIZE);
    uint32_t journal_start_block = 2 + gdt_blocks;
    if (first_data_block != journal_start_block + NEVFS_JOURNAL_BLOCKS) return -1;

    *geometry = (NevfsGeometry){
        .block_size = block_size,
        .blocks_count = blocks_count,
        .inodes_count = inodes_count,
        .blocks_per_group = blocks_per_group,
        .inodes_per_group = inodes_per_group,
        .first_data_block = first_data_block,
        .num_groups = num_groups,
        .gdt_blocks = gdt_blocks,
        .journal_start_block = journal_start_block,
        .inode_size = (uint16_t)inode_size,
    };
    return 0;
}
