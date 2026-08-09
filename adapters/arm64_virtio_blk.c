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
extern void  kfree(void* ptr);

// ============================================================================
// Virtio-blk Protocol
// ============================================================================

// Request types
#define VIRTIO_BLK_T_IN    0
#define VIRTIO_BLK_T_OUT   1
#define VIRTIO_BLK_T_FLUSH 4
#define VIRTIO_BLK_F_FLUSH (1ULL << 9)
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
#define VIRTIO_BLK_DMA_SECTORS 8
#define VIRTIO_BLK_DMA_DATA_SIZE (VIRTIO_BLK_DMA_SECTORS * BLOCK_SIZE)
#define VIRTIO_BLK_DMA_SIZE \
    (sizeof(VirtioBlkReqHeader) + VIRTIO_BLK_DMA_DATA_SIZE + 1)

typedef struct {
    IBlockDevice   interface;
    VirtioTransport vt;
    uint64_t       num_sectors;

    // One contiguous, persistent request/header/data/status DMA allocation.
    uint8_t*           dma_buffer;
    int                dma_order;
} VirtioBlkDev;

// ============================================================================
// IBlockDevice VTable Implementation
// ============================================================================

static int virtio_blk_submit_request(VirtioBlkDev* dev, uint32_t type,
                                      uint32_t sector, void* buffer,
                                      uint32_t count) {
    int is_flush = type == VIRTIO_BLK_T_FLUSH;
    if (!is_flush && (uint64_t)sector + count > dev->num_sectors) return -1;
    if (!is_flush && count == 0) return 0;
    if (!is_flush && (!buffer || count > VIRTIO_BLK_DMA_SECTORS)) return -1;

    VirtioTransport* vt = &dev->vt;
    uint64_t irq_state = spinlock_acquire_irqsave(&vt->queue_lock);
    if (vt->failed) {
        spinlock_release(&vt->queue_lock);
        spinlock_irq_restore(irq_state);
        return -1;
    }

    size_t byte_count = (size_t)count * BLOCK_SIZE;
    VirtioBlkReqHeader* req_hdr = (VirtioBlkReqHeader*)dev->dma_buffer;
    uint8_t* dma_data = dev->dma_buffer + sizeof(VirtioBlkReqHeader);
    uint8_t* req_status = dma_data + VIRTIO_BLK_DMA_DATA_SIZE;
    if (type == VIRTIO_BLK_T_OUT) {
        const uint8_t* source = (const uint8_t*)buffer;
        for (size_t i = 0; i < byte_count; i++) dma_data[i] = source[i];
    }

    req_hdr->type = type;
    req_hdr->reserved = 0;
    req_hdr->sector = sector;
    *req_status = 0xFF;

    // Descriptor 0: request header (device-readable)
    vt->desc[0].addr = (uint64_t)(uintptr_t)req_hdr;
    vt->desc[0].len = sizeof(VirtioBlkReqHeader);
    vt->desc[0].flags = VRING_DESC_F_NEXT;
    vt->desc[0].next = is_flush ? 2 : 1;

    // Descriptor 1: data buffer
    vt->desc[1].addr = (uint64_t)(uintptr_t)dma_data;
    vt->desc[1].len = (uint32_t)byte_count;
    vt->desc[1].flags = VRING_DESC_F_NEXT;
    if (type == VIRTIO_BLK_T_IN) vt->desc[1].flags |= VRING_DESC_F_WRITE;
    vt->desc[1].next = 2;

    // Descriptor 2: status byte (device-writable)
    vt->desc[2].addr = (uint64_t)(uintptr_t)req_status;
    vt->desc[2].len = 1;
    vt->desc[2].flags = VRING_DESC_F_WRITE;
    vt->desc[2].next = 0;

    virtio_submit(vt, 0);

    int result = virtio_poll_completion(vt, 10000000);

    if (result < 0) {
        LOG_ERROR_X("virtio-blk: timeout, used->idx=", vt->used->idx);
        // Reset stops DMA before the caller's buffer can leave scope. This
        // single-queue device can then reuse its contiguous vring safely.
        if (virtio_recover_queue(vt) < 0) {
            LOG_ERROR0("virtio-blk: recovery failed; device offline\n");
        }
        spinlock_release(&vt->queue_lock);
        spinlock_irq_restore(irq_state);
        return -1;
    }

    if (*req_status != VIRTIO_BLK_S_OK) {
        LOG_ERROR_X("virtio-blk: error, status=", *req_status);
        spinlock_release(&vt->queue_lock);
        spinlock_irq_restore(irq_state);
        return -1;
    }

    if (type == VIRTIO_BLK_T_IN) {
        uint8_t* destination = (uint8_t*)buffer;
        for (size_t i = 0; i < byte_count; i++) destination[i] = dma_data[i];
    }

    spinlock_release(&vt->queue_lock);
    spinlock_irq_restore(irq_state);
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

static int virtio_blk_flush_block(IBlockDevice* self) {
    VirtioBlkDev* dev = (VirtioBlkDev*)self;
    if (!(dev->vt.negotiated_features & VIRTIO_BLK_F_FLUSH)) return -1;
    return virtio_blk_submit_request(dev, VIRTIO_BLK_T_FLUSH, 0, NULL, 0) < 0
        ? -1 : 0;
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
    .flush = virtio_blk_flush_block,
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

    if (virtio_device_init(&vt, VIRTIO_DEVICE_ID_BLK,
                           VIRTIO_BLK_F_FLUSH) < 0
        || !(vt.negotiated_features & VIRTIO_BLK_F_FLUSH)) {
        LOG_ERROR0("virtio-blk: device init failed\n");
        return NULL;
    }

    // Allocate device struct
    VirtioBlkDev* dev = (VirtioBlkDev*)kmalloc(sizeof(VirtioBlkDev));
    if (!dev) return NULL;

    uint8_t* p = (uint8_t*)dev;
    for (size_t i = 0; i < sizeof(VirtioBlkDev); i++) p[i] = 0;

    dev->vt = vt;
    dev->dma_order = -1;
    dev->dma_buffer = (uint8_t*)virtio_dma_alloc(VIRTIO_BLK_DMA_SIZE, &dev->dma_order);
    if (!dev->dma_buffer) {
        kfree(dev);
        return NULL;
    }

    // Set up virtqueue
    if (virtio_setup_queue(&dev->vt, 0, VIRTIO_BLK_QUEUE_SIZE) < 0) {
        LOG_ERROR0("virtio-blk: queue setup failed\n");
        virtio_dma_free(dev->dma_buffer, dev->dma_order);
        kfree(dev);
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
