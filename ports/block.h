//
// Block Device Interface for Neva Microkernel
// Provides abstraction for raw block storage devices
//

#pragma once
#include "object.h"
#include <stdint.h>

#define BLOCK_SIZE 512  // Standard sector size

// --- The Block Device Contract ---
typedef struct IBlockDevice IBlockDevice;

typedef struct {
    INevaObjectVTable base_vtable;
    
    // Read sectors into buffer (method 1)
    // Returns: number of sectors read, or -1 on error
    int (*read)(IBlockDevice* self, uint32_t sector, void* buffer, uint32_t count);
    
    // Write sectors from buffer (method 2)
    // Returns: number of sectors written, or -1 on error  
    int (*write)(IBlockDevice* self, uint32_t sector, const void* buffer, uint32_t count);
    
    // Get total number of sectors (method 3)
    uint64_t (*get_size)(IBlockDevice* self);
} IBlockDeviceVTable;

struct IBlockDevice {
    NevaObject base;
};

// --- Block Device Types ---
typedef enum {
    BLOCK_DEV_TYPE_RAM = 0,   // RAM-backed (for testing)
    BLOCK_DEV_TYPE_SD = 1,    // SD card
    BLOCK_DEV_TYPE_EMMC = 2,  // eMMC
    BLOCK_DEV_TYPE_NAND = 3,  // NAND flash
    BLOCK_DEV_TYPE_VIRTIO = 4, // virtio-blk (QEMU)
} BlockDeviceType;

// --- Initialization Functions ---
IBlockDevice* block_device_ram_init(uint8_t* buffer, uint64_t num_sectors);
IBlockDevice* virtio_blk_init(void);
IBlockDevice* virtio_blk_init_nth(int skip_count);