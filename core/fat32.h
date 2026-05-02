//
// FAT32 Filesystem Header for Neva Microkernel
//

#pragma once
#include "vfs.h"
#include "block.h"

// Mount a FAT32 filesystem from a block device
IVfs* fat32_mount(IBlockDevice* block_dev);

// Create a test FAT32 volume in RAM (for testing purposes)
int fat32_create_test_volume(uint8_t* buffer, uint64_t num_sectors);