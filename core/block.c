//
// Block Device Implementation for Neva Microkernel
// Provides RAM-backed storage for testing filesystems
//

#include "block.h"
#include "block_user_access.h"
#include <stddef.h>

typedef struct {
    IBlockDevice interface;
    uint8_t* buffer;
    uint64_t num_sectors;
} RamBlockDevice;

// --- IBlockDevice Implementation ---

static int ram_block_read(IBlockDevice* self, uint32_t sector, void* buffer, uint32_t count) {
    RamBlockDevice* dev = (RamBlockDevice*)self;
    
    if ((uint64_t)sector + count > dev->num_sectors) {
        return -1;  // Out of bounds
    }
    
    const uint8_t* src = dev->buffer + (sector * BLOCK_SIZE);
    uint8_t* dst = (uint8_t*)buffer;
    
    size_t bytes = count * BLOCK_SIZE;
    for (size_t i = 0; i < bytes; i++) {
        dst[i] = src[i];
    }
    
    return count;
}

static int ram_block_write(IBlockDevice* self, uint32_t sector, const void* buffer, uint32_t count) {
    RamBlockDevice* dev = (RamBlockDevice*)self;
    
    if ((uint64_t)sector + count > dev->num_sectors) {
        return -1;  // Out of bounds
    }
    
    uint8_t* dst = dev->buffer + (sector * BLOCK_SIZE);
    const uint8_t* src = (const uint8_t*)buffer;
    
    size_t bytes = count * BLOCK_SIZE;
    for (size_t i = 0; i < bytes; i++) {
        dst[i] = src[i];
    }
    
    return count;
}

static uint64_t ram_block_get_size(IBlockDevice* self) {
    RamBlockDevice* dev = (RamBlockDevice*)self;
    return dev->num_sectors;
}

static int ram_block_flush(IBlockDevice* self) {
    (void)self;
    return 0;
}

static uint64_t ram_block_rpc_trusted(NevaObject* self, const NevaMessage* msg) {
    IBlockDevice* dev = (IBlockDevice*)self;
    
    switch (msg->method) {
        case BLOCK_RPC_READ:
            return ram_block_read(dev,
                                  (uint32_t)(msg->arg0 & 0xFFFFFFFF),
                                  (void*)msg->arg1,
                                  (uint32_t)(msg->arg2 & 0xFFFFFFFF));
        case BLOCK_RPC_WRITE:
            return ram_block_write(dev,
                                   (uint32_t)(msg->arg0 & 0xFFFFFFFF),
                                   (const void*)msg->arg1,
                                   (uint32_t)(msg->arg2 & 0xFFFFFFFF));
        case BLOCK_RPC_GET_SIZE:
            return ram_block_get_size(dev);
        default:
            return -1;
    }
}

static uint64_t ram_block_rpc(NevaObject* self, const NevaMessage* msg) {
    return block_dispatch_with_user_copy(self, msg, ram_block_rpc_trusted);
}

static const IBlockDeviceVTable ram_block_vtable = {
    .base_vtable = { .rpc = ram_block_rpc, .get_type = NULL, .destroy = NULL },
    .read = ram_block_read,
    .write = ram_block_write,
    .get_size = ram_block_get_size,
    .flush = ram_block_flush,
};

// --- Initialization ---

IBlockDevice* block_device_ram_init(uint8_t* buffer, uint64_t num_sectors) {
    // We need to allocate the device structure
    // For now, we'll use a static instance for simplicity
    // In production, this would be dynamically allocated
    
    extern void* kmalloc(size_t size);
    
    RamBlockDevice* dev = (RamBlockDevice*)kmalloc(sizeof(RamBlockDevice));
    if (!dev) return NULL;
    
    object_init_typed(&dev->interface.base,
                      (const INevaObjectVTable*)&ram_block_vtable,
                      NEVA_OBJECT_BLOCK);
    dev->buffer = buffer;
    dev->num_sectors = num_sectors;
    
    return &dev->interface;
}
