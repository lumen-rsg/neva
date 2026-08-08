//
// Framebuffer Device for Neva Microkernel
//
// Wraps the virtio-GPU framebuffer as a named kernel object ("fb0").
// The compositor can map the framebuffer into its address space via FB_RPC_MAP,
// which creates a ShmRegion wrapping the existing GPU pages.
//

#include "fb.h"
#include "object.h"
#include "shm.h"
#include "handle.h"
#include "thread.h"
#include "debug.h"
#include <stdint.h>
#include <stddef.h>

// Forward declarations for the virtio-gpu driver API
extern void virtio_gpu_get_fb_info(void** fb_mem, uint32_t* width, uint32_t* height);
extern uintptr_t* virtio_gpu_get_fb_pages(uint32_t* out_count);
extern void virtio_gpu_flush_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h);

// Cached framebuffer info
static uint32_t fb_width;
static uint32_t fb_height;
static int fb_available;

// The fb0 kernel object
static NevaObject fb0_obj;

static const char* fbdev_get_type(NevaObject* self) {
    (void)self;
    return "fb0";
}

static void fbdev_destroy(NevaObject* self) {
    (void)self;
}

static uint64_t fbdev_rpc(NevaObject* self, const NevaMessage* msg) {
    (void)self;

    if (!fb_available) return (uint64_t)-1;

    switch (msg->method) {
    case FB_RPC_GET_INFO: {
        return ((uint64_t)fb_width << 32) | (uint64_t)fb_height;
    }

    case FB_RPC_MAP: {
        // Disable text-mode cursor — compositor now owns the display
        extern void fb_console_set_cursor_enabled(int enabled);
        fb_console_set_cursor_enabled(0);

        uint32_t page_count;
        uintptr_t* pages = virtio_gpu_get_fb_pages(&page_count);
        if (!pages || page_count == 0) return (uint64_t)-1;

        ShmRegion* shm = shm_create_from_pages(pages, page_count);
        if (!shm) return (uint64_t)-1;

        NevaThread* current = scheduler_current_thread();
        if (!current) {
            if (shm->base.vtable->destroy)
                shm->base.vtable->destroy(&shm->base);
            return (uint64_t)-1;
        }

        neva_handle_t h = process_handle_register(current, &shm->base,
                                                    HANDLE_RIGHT_ALL);
        if (h == NEVA_INVALID_HANDLE) {
            if (shm->base.vtable->destroy)
                shm->base.vtable->destroy(&shm->base);
            return (uint64_t)-1;
        }

        return (uint64_t)h;
    }

    case FB_RPC_FLUSH: {
        uint32_t x = (uint32_t)msg->arg0;
        uint32_t y = (uint32_t)msg->arg1;
        uint32_t w = (uint32_t)(msg->arg2 >> 16);
        uint32_t h = (uint32_t)(msg->arg2 & 0xFFFF);
        virtio_gpu_flush_rect(x, y, w, h);
        return 0;
    }

    default:
        return (uint64_t)-1;
    }
}

static const INevaObjectVTable fbdev_vtable = {
    .destroy  = fbdev_destroy,
    .get_type = fbdev_get_type,
    .rpc      = fbdev_rpc,
};

void fbdev_init(void) {
    void* fb_mem;
    virtio_gpu_get_fb_info(&fb_mem, &fb_width, &fb_height);
    if (!fb_mem) return;

    fb_available = 1;

    object_init_typed(&fb0_obj, &fbdev_vtable, NEVA_OBJECT_FRAMEBUFFER);

    extern void ns_register(const char* name, NevaObject* obj, uint32_t rights, uint32_t target_pid);
    ns_register("fb0", &fb0_obj, HANDLE_RIGHT_ALL, 0);

    LOG_INFO_U("fbdev: registered fb0 (", fb_width);
    LOG_INFO_U("x", fb_height);
    LOG_INFO0(")\n");
}
