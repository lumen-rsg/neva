//
// Virtio-GPU Driver for Neva OS (QEMU virt, ARM64)
//
// Detects virtio-gpu (device_id=16), initializes 2D mode,
// allocates a framebuffer, and provides flush primitives.
// Uses synchronous polling on the control virtqueue.
//

#include "debug.h"
#include "pmm.h"
#include "virtio_mmio.h"
#include <stdint.h>
#include <stddef.h>

extern void* kmalloc(size_t size);
extern void  kfree(void* ptr);

// ============================================================================
// Virtio-GPU Protocol Structures
// ============================================================================

// Control header — prefix of every command and response (24 bytes)
typedef struct {
    uint32_t type;
    uint32_t flags;
    uint64_t fence_id;
    uint32_t ctx_id;
    uint32_t padding;
} VirtioGpuCtrlHeader;

_Static_assert(sizeof(VirtioGpuCtrlHeader) == 24, "VirtioGpuCtrlHeader must be 24 bytes");

// Rectangle (used in multiple commands)
typedef struct {
    uint32_t x, y, width, height;
} VirtioGpuRect;

// Response to GET_DISPLAY_INFO (up to 16 scanouts)
typedef struct {
    VirtioGpuCtrlHeader header;
    struct {
        VirtioGpuRect r;
        uint32_t enabled;
        uint32_t flags;
    } pmodes[16];
} VirtioGpuRespDisplayInfo;

_Static_assert(sizeof(VirtioGpuRespDisplayInfo) == 408, "VirtioGpuRespDisplayInfo size");

// RESOURCE_CREATE_2D command
typedef struct {
    VirtioGpuCtrlHeader header;
    uint32_t resource_id;
    uint32_t format;
    uint32_t width;
    uint32_t height;
} VirtioGpuResourceCreate2D;

// RESOURCE_ATTACH_BACKING command (followed by N mem entries)
typedef struct {
    VirtioGpuCtrlHeader header;
    uint32_t resource_id;
    uint32_t nr_entries;
} VirtioGpuResourceAttachBacking;

// Memory entry for scatter-gather
typedef struct {
    uint64_t addr;
    uint32_t length;
    uint32_t padding;
} VirtioGpuMemEntry;

_Static_assert(sizeof(VirtioGpuMemEntry) == 16, "VirtioGpuMemEntry must be 16 bytes");

// SET_SCANOUT command
typedef struct {
    VirtioGpuCtrlHeader header;
    VirtioGpuRect rect;
    uint32_t scanout_id;
    uint32_t resource_id;
} VirtioGpuSetScanout;

// TRANSFER_TO_HOST_2D command
typedef struct {
    VirtioGpuCtrlHeader header;
    VirtioGpuRect rect;
    uint64_t offset;
    uint32_t resource_id;
    uint32_t padding;
} VirtioGpuTransferToHost2D;

// RESOURCE_FLUSH command
typedef struct {
    VirtioGpuCtrlHeader header;
    VirtioGpuRect rect;
    uint32_t resource_id;
    uint32_t padding;
} VirtioGpuResourceFlush;

// Generic no-data response (for most commands)
typedef struct {
    VirtioGpuCtrlHeader header;
} VirtioGpuRespNodata;

// Command types
#define VIRTIO_GPU_CMD_GET_DISPLAY_INFO      0x0100
#define VIRTIO_GPU_CMD_RESOURCE_CREATE_2D    0x0101
#define VIRTIO_GPU_CMD_RESOURCE_UNREF        0x0102
#define VIRTIO_GPU_CMD_SET_SCANOUT           0x0103
#define VIRTIO_GPU_CMD_RESOURCE_FLUSH        0x0104
#define VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D   0x0105
#define VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING 0x0106

// Response types
#define VIRTIO_GPU_RESP_OK_NODATA           0x1100
#define VIRTIO_GPU_RESP_OK_DISPLAY_INFO     0x1101

// Pixel format
#define VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM    2

// ============================================================================
// Driver State
// ============================================================================

#define VIRTIO_GPU_QUEUE_SIZE  8
#define VIRTIO_GPU_RESOURCE_ID 1
#define VIRTIO_GPU_MAX_PAGES   2048  // Max 8MB framebuffer

typedef struct {
    VirtioTransport ctrl_vt;      // Control virtqueue
    VirtioTransport cursor_vt;    // Cursor virtqueue (minimal)

    uint32_t   version;
    uint32_t   transport_idx;

    // Display
    uint32_t   width, height;

    // Framebuffer pages (PMM-allocated, identity-mapped)
    uintptr_t  fb_pages[VIRTIO_GPU_MAX_PAGES];
    size_t     fb_page_count;
    size_t     fb_size;
} VirtioGpuDev;

static VirtioGpuDev* g_gpu_dev;

// ============================================================================
// Control Queue Command Submission (2-descriptor chain)
// ============================================================================

static int virtio_gpu_send_ctrl(VirtioGpuDev* dev,
                                 void* cmd, size_t cmd_len,
                                 void* resp, size_t resp_len) {
    VirtioTransport* vt = &dev->ctrl_vt;
    if (!cmd || !resp || cmd_len == 0 || resp_len == 0
        || cmd_len > UINT32_MAX || resp_len > UINT32_MAX
        || cmd_len > SIZE_MAX - resp_len) {
        return -1;
    }

    int dma_order = -1;
    uint8_t* dma_buffer = (uint8_t*)virtio_dma_alloc(cmd_len + resp_len, &dma_order);
    if (!dma_buffer) return -1;
    uint8_t* dma_cmd = dma_buffer;
    uint8_t* dma_resp = dma_buffer + cmd_len;
    for (size_t i = 0; i < cmd_len; i++) dma_cmd[i] = ((const uint8_t*)cmd)[i];
    for (size_t i = 0; i < resp_len; i++) dma_resp[i] = 0;

    uint64_t irq_state = spinlock_acquire_irqsave(&vt->queue_lock);
    if (vt->failed) {
        spinlock_release(&vt->queue_lock);
        spinlock_irq_restore(irq_state);
        virtio_dma_free(dma_buffer, dma_order);
        return -1;
    }

    // Descriptor 0: command (device-readable, has NEXT)
    vt->desc[0].addr = (uint64_t)(uintptr_t)dma_cmd;
    vt->desc[0].len = (uint32_t)cmd_len;
    vt->desc[0].flags = VRING_DESC_F_NEXT;
    vt->desc[0].next = 1;

    // Descriptor 1: response (device-writable)
    vt->desc[1].addr = (uint64_t)(uintptr_t)dma_resp;
    vt->desc[1].len = (uint32_t)resp_len;
    vt->desc[1].flags = VRING_DESC_F_WRITE;
    vt->desc[1].next = 0;

    virtio_submit(vt, 0);

    // Poll for completion
    int result = virtio_poll_completion(vt, 50000000);

    if (result < 0) {
        LOG_ERROR0("virtio-gpu: command timeout\n");
        // GPU resources need a full replay after reset. Fail closed for this
        // boot, but synchronously stop DMA before stack command buffers expire.
        int reset_result = virtio_device_reset(vt, 1000000);
        dev->cursor_vt.failed = 1;
        spinlock_release(&vt->queue_lock);
        spinlock_irq_restore(irq_state);
        // A stuck reset cannot prove DMA stopped, so retain the allocation.
        if (reset_result == 0) virtio_dma_free(dma_buffer, dma_order);
        return -1;
    }

    for (size_t i = 0; i < resp_len; i++) ((uint8_t*)resp)[i] = dma_resp[i];
    spinlock_release(&vt->queue_lock);
    spinlock_irq_restore(irq_state);
    virtio_dma_free(dma_buffer, dma_order);
    return 0;
}

// ============================================================================
// Public API
// ============================================================================

void virtio_gpu_get_fb_info(void** fb_mem, uint32_t* width, uint32_t* height) {
    if (!g_gpu_dev) return;
    // Return first page as the base (identity-mapped)
    if (fb_mem) *fb_mem = (void*)g_gpu_dev->fb_pages[0];
    if (width) *width = g_gpu_dev->width;
    if (height) *height = g_gpu_dev->height;
}

// Expose framebuffer page array for the fbdev wrapper
uintptr_t* virtio_gpu_get_fb_pages(uint32_t* out_count) {
    if (!g_gpu_dev) { *out_count = 0; return NULL; }
    *out_count = (uint32_t)g_gpu_dev->fb_page_count;
    return g_gpu_dev->fb_pages;
}

// Get a pointer to the pixel at (x, y) in the framebuffer.
// Pages are identity-mapped, so each page's physical address is a valid VA.
uint32_t* virtio_gpu_fb_pixel_ptr(uint32_t x, uint32_t y) {
    if (!g_gpu_dev) return NULL;
    size_t byte_offset = (size_t)y * g_gpu_dev->width * 4 + (size_t)x * 4;
    size_t page_idx = byte_offset / 4096;
    size_t page_off = byte_offset % 4096;
    if (page_idx >= g_gpu_dev->fb_page_count) return NULL;
    return (uint32_t*)(g_gpu_dev->fb_pages[page_idx] + page_off);
}

// Bulk copy within the framebuffer (page-aware).
extern void* memcpy(void* dest, const void* src, size_t n);

void virtio_gpu_fb_memcpy(size_t dst_offset, size_t src_offset, size_t len) {
    if (!g_gpu_dev || len == 0) return;
    VirtioGpuDev* dev = g_gpu_dev;

    while (len > 0) {
        size_t src_page = src_offset / 4096;
        size_t src_page_off = src_offset % 4096;
        size_t dst_page = dst_offset / 4096;
        size_t dst_page_off = dst_offset % 4096;

        if (src_page >= dev->fb_page_count || dst_page >= dev->fb_page_count) break;

        size_t src_chunk = 4096 - src_page_off;
        size_t dst_chunk = 4096 - dst_page_off;
        size_t chunk = src_chunk < dst_chunk ? src_chunk : dst_chunk;
        if (chunk > len) chunk = len;

        uint8_t* src_ptr = (uint8_t*)dev->fb_pages[src_page] + src_page_off;
        uint8_t* dst_ptr = (uint8_t*)dev->fb_pages[dst_page] + dst_page_off;
        memcpy(dst_ptr, src_ptr, chunk);

        src_offset += chunk;
        dst_offset += chunk;
        len -= chunk;
    }
}

// Fill a region of the framebuffer with a solid color (page-aware).
void virtio_gpu_fb_fill(size_t offset, uint32_t color, size_t pixel_count) {
    if (!g_gpu_dev || pixel_count == 0) return;
    VirtioGpuDev* dev = g_gpu_dev;

    for (size_t i = 0; i < pixel_count; i++) {
        size_t page = offset / 4096;
        size_t page_off = offset % 4096;
        if (page >= dev->fb_page_count) break;
        *(uint32_t*)(dev->fb_pages[page] + page_off) = color;
        offset += 4;
    }
}

void virtio_gpu_flush_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    if (!g_gpu_dev) return;
    VirtioGpuDev* dev = g_gpu_dev;

    // TRANSFER_TO_HOST_2D: push the dirty rect from guest memory to the resource
    VirtioGpuTransferToHost2D xfer;
    uint8_t* xp = (uint8_t*)&xfer;
    for (size_t i = 0; i < sizeof(xfer); i++) xp[i] = 0;
    xfer.header.type = VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D;
    xfer.rect.x = x;
    xfer.rect.y = y;
    xfer.rect.width = w;
    xfer.rect.height = h;
    xfer.offset = (uint64_t)y * dev->width * 4 + (uint64_t)x * 4;
    xfer.resource_id = VIRTIO_GPU_RESOURCE_ID;

    VirtioGpuRespNodata xfer_resp;
    if (virtio_gpu_send_ctrl(dev, &xfer, sizeof(xfer), &xfer_resp, sizeof(xfer_resp)) < 0)
        return;

    // RESOURCE_FLUSH: tell device to display the rect
    VirtioGpuResourceFlush flush;
    uint8_t* fp = (uint8_t*)&flush;
    for (size_t i = 0; i < sizeof(flush); i++) fp[i] = 0;
    flush.header.type = VIRTIO_GPU_CMD_RESOURCE_FLUSH;
    flush.rect.x = x;
    flush.rect.y = y;
    flush.rect.width = w;
    flush.rect.height = h;
    flush.resource_id = VIRTIO_GPU_RESOURCE_ID;

    VirtioGpuRespNodata flush_resp;
    virtio_gpu_send_ctrl(dev, &flush, sizeof(flush), &flush_resp, sizeof(flush_resp));
}

// ============================================================================
// Initialization
// ============================================================================

void virtio_gpu_init(void) {
    // 1. Scan for virtio-gpu (device_id == 16)
    VirtioTransport base_vt;
    if (virtio_scan(VIRTIO_DEVICE_ID_GPU, 0, &base_vt) < 0) {
        LOG_INFO0("virtio-gpu: no device found\n");
        return;
    }

    LOG_INFO0("virtio-gpu: device found\n");

    // 2. Reset + negotiate
    if (virtio_device_init(&base_vt, VIRTIO_DEVICE_ID_GPU, 0) < 0) {
        LOG_ERROR0("virtio-gpu: device init failed\n");
        return;
    }

    // 3. Allocate device struct
    VirtioGpuDev* dev = (VirtioGpuDev*)kmalloc(sizeof(VirtioGpuDev));
    if (!dev) {
        LOG_ERROR0("virtio-gpu: failed to alloc device struct\n");
        return;
    }
    uint8_t* dp = (uint8_t*)dev;
    for (size_t i = 0; i < sizeof(VirtioGpuDev); i++) dp[i] = 0;
    dev->version = base_vt.version;
    dev->transport_idx = base_vt.transport_idx;
    g_gpu_dev = dev;

    // 4. Setup controlq (queue 0)
    dev->ctrl_vt = base_vt;
    if (virtio_setup_queue(&dev->ctrl_vt, 0, VIRTIO_GPU_QUEUE_SIZE) < 0) {
        LOG_ERROR0("virtio-gpu: failed to setup controlq\n");
        return;
    }

    // 5. Setup cursorq (queue 1) — check if it exists first
    dev->cursor_vt = base_vt;
    virtio_write(base_vt.mmio_base, VIRTIO_MMIO_QUEUE_SEL, 1);
    uint32_t cursor_max = virtio_read(base_vt.mmio_base, VIRTIO_MMIO_QUEUE_NUM_MAX);
    if (cursor_max > 0) {
        virtio_setup_queue(&dev->cursor_vt, 1, VIRTIO_GPU_QUEUE_SIZE);
    }

    // 6. DRIVER_OK
    virtio_driver_ok(&dev->ctrl_vt);

    // 7. GET_DISPLAY_INFO
    VirtioGpuCtrlHeader disp_cmd;
    uint8_t* dcp = (uint8_t*)&disp_cmd;
    for (size_t i = 0; i < sizeof(disp_cmd); i++) dcp[i] = 0;
    disp_cmd.type = VIRTIO_GPU_CMD_GET_DISPLAY_INFO;

    VirtioGpuRespDisplayInfo disp_info;
    if (virtio_gpu_send_ctrl(dev, &disp_cmd, sizeof(disp_cmd),
                              &disp_info, sizeof(disp_info)) < 0) {
        LOG_ERROR0("virtio-gpu: GET_DISPLAY_INFO failed\n");
        return;
    }

    if (disp_info.header.type != VIRTIO_GPU_RESP_OK_DISPLAY_INFO ||
        disp_info.pmodes[0].enabled == 0) {
        LOG_ERROR0("virtio-gpu: no display enabled\n");
        return;
    }

    dev->width = disp_info.pmodes[0].r.width;
    dev->height = disp_info.pmodes[0].r.height;
    LOG_INFO_U("virtio-gpu: resolution ", dev->width);
    LOG_INFO_U("x", dev->height);
    LOG_INFO0("\n");

    // 8. Allocate framebuffer pages from PMM (heap too small for 4MB)
    dev->fb_size = (size_t)dev->width * dev->height * 4;
    dev->fb_page_count = (dev->fb_size + 4095) / 4096;

    if (dev->fb_page_count > VIRTIO_GPU_MAX_PAGES) {
        LOG_ERROR0("virtio-gpu: framebuffer too large\n");
        return;
    }

    for (size_t i = 0; i < dev->fb_page_count; i++) {
        uintptr_t phys = pmm_alloc_page();
        if (phys == 0) {
            LOG_ERROR_U("virtio-gpu: failed to alloc FB page ", i);
            LOG_INFO0("\n");
            return;
        }
        dev->fb_pages[i] = phys;
        // Zero the page (identity-mapped, so phys == VA)
        uint8_t* p = (uint8_t*)phys;
        for (size_t j = 0; j < 4096; j++) p[j] = 0;
    }

    LOG_INFO_U("virtio-gpu: framebuffer ", dev->fb_page_count);
    LOG_INFO0(" pages allocated\n");

    // 9. RESOURCE_CREATE_2D
    VirtioGpuResourceCreate2D create_cmd;
    uint8_t* ccp = (uint8_t*)&create_cmd;
    for (size_t i = 0; i < sizeof(create_cmd); i++) ccp[i] = 0;
    create_cmd.header.type = VIRTIO_GPU_CMD_RESOURCE_CREATE_2D;
    create_cmd.resource_id = VIRTIO_GPU_RESOURCE_ID;
    create_cmd.format = VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM;
    create_cmd.width = dev->width;
    create_cmd.height = dev->height;

    VirtioGpuRespNodata create_resp;
    if (virtio_gpu_send_ctrl(dev, &create_cmd, sizeof(create_cmd),
                              &create_resp, sizeof(create_resp)) < 0) {
        LOG_ERROR0("virtio-gpu: RESOURCE_CREATE_2D failed\n");
        return;
    }
    if (create_resp.header.type != VIRTIO_GPU_RESP_OK_NODATA) {
        LOG_ERROR_X("virtio-gpu: CREATE_2D error type=", create_resp.header.type);
        return;
    }

    // 10. RESOURCE_ATTACH_BACKING — scatter-gather list of all FB pages
    {
        size_t msg_size = sizeof(VirtioGpuResourceAttachBacking) +
                          dev->fb_page_count * sizeof(VirtioGpuMemEntry);
        void* msg_buf = kmalloc(msg_size);
        if (!msg_buf) {
            LOG_ERROR0("virtio-gpu: failed to alloc attach-backing msg\n");
            return;
        }
        uint8_t* bp = (uint8_t*)msg_buf;
        for (size_t i = 0; i < msg_size; i++) bp[i] = 0;

        VirtioGpuResourceAttachBacking* attach_hdr =
            (VirtioGpuResourceAttachBacking*)msg_buf;
        attach_hdr->header.type = VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING;
        attach_hdr->resource_id = VIRTIO_GPU_RESOURCE_ID;
        attach_hdr->nr_entries = (uint32_t)dev->fb_page_count;

        VirtioGpuMemEntry* entries =
            (VirtioGpuMemEntry*)(bp + sizeof(VirtioGpuResourceAttachBacking));
        for (size_t i = 0; i < dev->fb_page_count; i++) {
            entries[i].addr = (uint64_t)dev->fb_pages[i];
            entries[i].length = 4096;
            entries[i].padding = 0;
        }

        VirtioGpuRespNodata attach_resp;
        if (virtio_gpu_send_ctrl(dev, msg_buf, msg_size,
                                  &attach_resp, sizeof(attach_resp)) < 0) {
            LOG_ERROR0("virtio-gpu: RESOURCE_ATTACH_BACKING failed\n");
            kfree(msg_buf);
            return;
        }
        kfree(msg_buf);
    }

    // 11. SET_SCANOUT
    VirtioGpuSetScanout scanout_cmd;
    uint8_t* sp = (uint8_t*)&scanout_cmd;
    for (size_t i = 0; i < sizeof(scanout_cmd); i++) sp[i] = 0;
    scanout_cmd.header.type = VIRTIO_GPU_CMD_SET_SCANOUT;
    scanout_cmd.rect.x = 0;
    scanout_cmd.rect.y = 0;
    scanout_cmd.rect.width = dev->width;
    scanout_cmd.rect.height = dev->height;
    scanout_cmd.scanout_id = 0;
    scanout_cmd.resource_id = VIRTIO_GPU_RESOURCE_ID;

    VirtioGpuRespNodata scanout_resp;
    if (virtio_gpu_send_ctrl(dev, &scanout_cmd, sizeof(scanout_cmd),
                              &scanout_resp, sizeof(scanout_resp)) < 0) {
        LOG_ERROR0("virtio-gpu: SET_SCANOUT failed\n");
        return;
    }

    // 12. Fill framebuffer with a solid color (dark teal: 0x00222A22)
    {
        uint32_t color = 0x00222A22;
        for (size_t p = 0; p < dev->fb_page_count; p++) {
            uint32_t* pixels = (uint32_t*)dev->fb_pages[p];
            for (size_t i = 0; i < 1024; i++) {
                pixels[i] = color;
            }
        }
    }

    // 13. Flush to display
    virtio_gpu_flush_rect(0, 0, dev->width, dev->height);

    LOG_INFO0("virtio-gpu: initialized\n");
}
