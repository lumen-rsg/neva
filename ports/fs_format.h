//
// Bounded parsers for filesystem superblocks used during mount.
//
#pragma once

#include <stddef.h>
#include <stdint.h>

#define FAT32_NEVA_JOURNAL_START   8U
#define FAT32_NEVA_JOURNAL_SECTORS 24U
#define NEVFS_JOURNAL_BLOCKS       16U

typedef struct {
    uint32_t sectors_per_cluster;
    uint32_t fat_start_sector;
    uint32_t data_start_sector;
    uint32_t total_clusters;
    uint32_t root_cluster;
} Fat32Geometry;

typedef struct {
    uint32_t block_size;
    uint32_t sectors_per_block;
    uint32_t blocks_per_group;
    uint32_t inodes_per_group;
    uint32_t blocks_count;
    uint32_t inodes_count;
    uint32_t first_data_block;
    uint32_t num_groups;
    uint16_t inode_size;
} Ext4Geometry;

typedef struct {
    uint32_t block_size;
    uint32_t blocks_count;
    uint32_t inodes_count;
    uint32_t blocks_per_group;
    uint32_t inodes_per_group;
    uint32_t first_data_block;
    uint32_t num_groups;
    uint32_t gdt_blocks;
    uint32_t journal_start_block;
    uint16_t inode_size;
} NevfsGeometry;

int fat32_parse_boot_sector(const void* data, size_t size,
                            uint64_t device_sectors, Fat32Geometry* geometry);
int ext4_parse_superblock(const void* data, size_t size,
                          uint64_t device_sectors, Ext4Geometry* geometry);
int nevfs_parse_superblock(const void* data, size_t size,
                           uint64_t device_sectors, NevfsGeometry* geometry);
