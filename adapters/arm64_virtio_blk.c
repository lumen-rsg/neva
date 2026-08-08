//
// Virtio-blk Driver for Neva OS (QEMU virt, ARM64)
//
// Implements IBlockDevice using the virtio-mmio transport.
// Uses synchronous polling (no interrupt-driven completion).
//

#include "block.h"
#include "block_user_access.h"
#include "debug.h"
#include "virtio_mmio.h"
#include "irq.h"
#include <stdint.h>
#include <stddef.h>

extern void* kmalloc(size_t size);

// ============================================================================
// Virtio-blk Protocol
// ============================================================================

// Request types
#define VIRTIO_BLK_T_IN    0
#define VIRTIO_BLK_T_OUT   1
#define VIRTIO_BLK_S_OK    0
#define VIRTIO_BLK_S_IOERR 1
#define VIRTIO_BLK_S_UNSUPP 2

// Block request header (device-readable, 16 bytes)
typedef struct {
    uint32_t type;
    uint32_t reserved;
    uint64_t sector;
} VirtioBlkReqHeader;

_Static_assert(sizeof(VirtioBlkReqHeader) == 16, "VirtioBlkReqHeader must be 16 bytes");

// ============================================================================
// Driver State
// ============================================================================

#define VIRTIO_BLK_QUEUE_SIZE 8

typedef struct {
    IBlockDevice   interface;
    VirtioTransport vt;
    uint64_t       num_sectors;

    // Per-request state (one outstanding request at a time)
    VirtioBlkReqHeader req_hdr;
    uint8_t            req_status;
} VirtioBlkDev;

// ============================================================================
// IBlockDevice VTable Implementation
// ============================================================================

static int virtio_blk_submit_request(VirtioBlkDev* dev, uint32_t type,
                                      uint32_t sector, void* buffer,
                                      uint32_t count) {
    if ((uint64_t)sector + count > dev->num_sectors) return -1;
    if (count == 0) return 0;

    VirtioTransport* vt = &dev->vt;

    dev->req_hdr.type = type;
    dev->req_hdr.reserved = 0;
    dev->req_hdr.sector = sector;
    dev->req_status = 0xFF;

    // Descriptor 0: request header (device-readable)
    vt->desc[0].addr = (uint64_t)(uintptr_t)&dev->req_hdr;
    vt->desc[0].len = sizeof(VirtioBlkReqHeader);
    vt->desc[0].flags = VRING_DESC_F_NEXT;
    vt->desc[0].next = 1;

    // Descriptor 1: data buffer
    vt->desc[1].addr = (uint64_t)(uintptr_t)buffer;
    vt->desc[1].len = count * BLOCK_SIZE;
    vt->desc[1].flags = VRING_DESC_F_NEXT;
    if (type == VIRTIO_BLK_T_IN) vt->desc[1].flags |= VRING_DESC_F_WRITE;
    vt->desc[1].next = 2;

    // Descriptor 2: status byte (device-writable)
    vt->desc[2].addr = (uint64_t)(uintptr_t)&dev->req_status;
    vt->desc[2].len = 1;
    vt->desc[2].flags = VRING_DESC_F_WRITE;
    vt->desc[2].next = 0;

    // Disable IRQs for submit+poll to prevent preemption
    irq_disable();
    virtio_submit(vt, 0);

    int result = virtio_poll_completion(vt, 10000000);
    irq_enable();

    if (result < 0) {
        LOG_ERROR_X("virtio-blk: timeout, used->idx=", vt->used->idx);
        return -1;
    }

    if (dev->req_status != VIRTIO_BLK_S_OK) {
        LOG_ERROR_X("virtio-blk: error, status=", dev->req_status);
        return -1;
    }

    return (int)count;
}

static int virtio_blk_read_block(IBlockDevice* self, uint32_t sector,
                                  void* buffer, uint32_t count) {
    VirtioBlkDev* dev = (VirtioBlkDev*)self;
    return virtio_blk_submit_request(dev, VIRTIO_BLK_T_IN, sector, buffer, count);
}

static int virtio_blk_write_block(IBlockDevice* self, uint32_t sector,
                                   const void* buffer, uint32_t count) {
    VirtioBlkDev* dev = (VirtioBlkDev*)self;
    return virtio_blk_submit_request(dev, VIRTIO_BLK_T_OUT, sector,
                                      (void*)buffer, count);
}

static uint64_t virtio_blk_get_size_block(IBlockDevice* self) {
    VirtioBlkDev* dev = (VirtioBlkDev*)self;
    return dev->num_sectors;
}

// RPC dispatch
static uint64_t virtio_blk_rpc_trusted(NevaObject* self, const NevaMessage* msg) {
    switch (msg->method) {
    case BLOCK_RPC_READ: return (uint64_t)virtio_blk_read_block((IBlockDevice*)self,
                (uint32_t)msg->arg0, (void*)msg->arg1, (uint32_t)msg->arg2);
    case BLOCK_RPC_WRITE: return (uint64_t)virtio_blk_write_block((IBlockDevice*)self,
                (uint32_t)msg->arg0, (const void*)msg->arg1, (uint32_t)msg->arg2);
    case BLOCK_RPC_GET_SIZE: return ((VirtioBlkDev*)self)->num_sectors;
    }
    return (uint64_t)-1;
}

static uint64_t virtio_blk_rpc(NevaObject* self, const NevaMessage* msg) {
    return block_dispatch_with_user_copy(self, msg, virtio_blk_rpc_trusted);
}

static const IBlockDeviceVTable virtio_blk_vtable = {
    .base_vtable = {
        .rpc = virtio_blk_rpc,
        .get_type = NULL,
        .destroy = NULL,
    },
    .read = virtio_blk_read_block,
    .write = virtio_blk_write_block,
    .get_size = virtio_blk_get_size_block,
};

// ============================================================================
// Public Initialization
// ============================================================================

IBlockDevice* virtio_blk_init(void) {
    return virtio_blk_init_nth(0);
}

IBlockDevice* virtio_blk_init_nth(int skip_count) {
    VirtioTransport vt;

    if (virtio_scan(VIRTIO_DEVICE_ID_BLK, skip_count, &vt) < 0) {
        if (skip_count == 0)
            LOG_INFO0("virtio-blk: no block device found\n");
        else
            LOG_INFO0("virtio-blk: no secondary block device found\n");
        return NULL;
    }

    LOG_INFO0("virtio-blk: device found\n");

    if (virtio_device_init(&vt, VIRTIO_DEVICE_ID_BLK, 0) < 0) {
        LOG_ERROR0("virtio-blk: device init failed\n");
        return NULL;
    }

    // Allocate device struct
    VirtioBlkDev* dev = (VirtioBlkDev*)kmalloc(sizeof(VirtioBlkDev));
    if (!dev) return NULL;

    uint8_t* p = (uint8_t*)dev;
    for (size_t i = 0; i < sizeof(VirtioBlkDev); i++) p[i] = 0;

    dev->vt = vt;

    // Set up virtqueue
    if (virtio_setup_queue(&dev->vt, 0, VIRTIO_BLK_QUEUE_SIZE) < 0) {
        LOG_ERROR0("virtio-blk: queue setup failed\n");
        return NULL;
    }

    // Read disk capacity from config space
    uint32_t cap_lo = virtio_read(dev->vt.mmio_base, VIRTIO_MMIO_CONFIG);
    uint32_t cap_hi = virtio_read(dev->vt.mmio_base, VIRTIO_MMIO_CONFIG + 4);
    dev->num_sectors = ((uint64_t)cap_hi << 32) | cap_lo;

    // DRIVER_OK
    virtio_driver_ok(&dev->vt);

    // Initialize object
    object_init_typed(&dev->interface.base,
                      (const INevaObjectVTable*)&virtio_blk_vtable,
                      NEVA_OBJECT_BLOCK);

    LOG_INFO_U("virtio-blk: online, sectors=", dev->num_sectors);
    LOG_INFO_U(" (", dev->num_sectors / 2);
    LOG_INFO0(" KB)\n");

    return &dev->interface;
}
