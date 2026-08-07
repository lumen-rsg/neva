//
// libdeco — Client library for the Neva display server (compositord)
//
// Header-only convenience wrappers for GUI applications and the WM.
//

#pragma once
#include "libneva.h"

// Extended IPC call that returns both retval and transferred handle.
static inline uint64_t sys_ipc_call_with_handle(uint32_t target_pid, uint32_t method,
                                                  uint64_t arg0, uint64_t arg1,
                                                  uint32_t transfer_handle,
                                                  uint32_t* out_handle) {
    register uint64_t x0 __asm__("x0") = target_pid;
    register uint64_t x1 __asm__("x1") = method;
    register uint64_t x2 __asm__("x2") = arg0;
    register uint64_t x3 __asm__("x3") = arg1;
    register uint64_t x4 __asm__("x4") = transfer_handle;
    register uint64_t x5 __asm__("x5") = 0; // no buffer
    register uint64_t x8 __asm__("x8") = SYS_IPC_CALL;
    __asm__ volatile("svc #0" : "+r"(x0), "+r"(x1)
        : "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x8) : "memory");
    if (out_handle) *out_handle = (uint32_t)x1;
    return x0;
}

// ============================================================================
// Client methods (used by GUI apps: guitest, terminal, ...)
// ============================================================================

#define COMP_CREATE_SURFACE  1
#define COMP_DESTROY_SURFACE 2
#define COMP_COMMIT          3
#define COMP_GET_KEYBOARD    4
#define COMP_GET_MOUSE       5

// Find the compositor's PID via the userspace nameserver.
static inline uint32_t deco_connect(void) {
    uint32_t my_pid = sys_getpid();
    for (uint32_t nspid = 10; nspid <= 20; nspid++) {
        if (nspid == my_pid) continue;
        uint64_t result = sys_ipc_call_buf(nspid, 4, "compositor", 10, 0, 0);
        if (result != (uint64_t)-1 && result != 0) {
            return (uint32_t)result;
        }
    }
    return 0;
}

// Create a rendering surface.
static inline uint32_t deco_create_surface(uint32_t compositor_pid,
                                            uint32_t width, uint32_t height,
                                            uint32_t** pixels) {
    uint32_t shm_handle = 0;
    uint64_t result = sys_ipc_call_with_handle(compositor_pid, COMP_CREATE_SURFACE,
                                                (uint64_t)width, (uint64_t)height, 0,
                                                &shm_handle);
    if (result == (uint64_t)-1 || shm_handle == 0) return 0;
    void* ptr = sys_shm_map(shm_handle);
    if (!ptr || (uintptr_t)ptr == (uintptr_t)-1) return 0;
    *pixels = (uint32_t*)ptr;
    return shm_handle;
}

// Signal that a region has been updated.
static inline int deco_commit(uint32_t compositor_pid,
                               uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    uint64_t packed = ((uint64_t)x << 48) | ((uint64_t)y << 32) |
                      ((uint64_t)w << 16) | (uint64_t)h;
    uint64_t result = sys_ipc_call(compositor_pid, COMP_COMMIT, 0, packed, 0);
    return (result == (uint64_t)-1) ? -1 : 0;
}

// Poll for a keyboard event. Returns packed (type << 48)|(code << 32)|value or 0.
static inline uint64_t deco_get_keyboard(uint32_t compositor_pid) {
    return sys_ipc_call(compositor_pid, COMP_GET_KEYBOARD, 0, 0, 0);
}

// Get mouse position. Returns packed (x << 32) | y.
static inline uint64_t deco_get_mouse(uint32_t compositor_pid) {
    return sys_ipc_call(compositor_pid, COMP_GET_MOUSE, 0, 0, 0);
}

// Destroy the surface.
static inline int deco_destroy_surface(uint32_t compositor_pid) {
    uint64_t result = sys_ipc_call(compositor_pid, COMP_DESTROY_SURFACE, 0, 0, 0);
    return (result == (uint64_t)-1) ? -1 : 0;
}

// ============================================================================
// WM methods (used by the window manager process)
// ============================================================================

#define COMP_REGISTER_WM      6
#define COMP_WM_POLL_EVENTS   7
#define COMP_WM_SET_RECT      8
#define COMP_WM_FORWARD_KEY   9
#define COMP_WM_SET_FOCUS     10
#define COMP_WM_CLOSE_SURFACE 11

// WM event types (top byte of packed event)
#define WM_EV_SURFACE_CREATED   1
#define WM_EV_SURFACE_DESTROYED 2
#define WM_EV_KEYBOARD          3
#define WM_EV_MOUSE_MOVE        4
#define WM_EV_MOUSE_BUTTON      5

// Register as the window manager. Returns packed (screen_w << 32) | screen_h.
static inline uint64_t deco_register_wm(uint32_t compositor_pid) {
    return sys_ipc_call(compositor_pid, COMP_REGISTER_WM, 0, 0, 0);
}

// Poll for next WM event. Returns packed event or 0.
static inline uint64_t deco_wm_poll_events(uint32_t compositor_pid) {
    return sys_ipc_call(compositor_pid, COMP_WM_POLL_EVENTS, 0, 0, 0);
}

// Set a surface's tile position. packed_rect = (x<<48)|(y<<32)|(w<<16)|h.
static inline int deco_wm_set_rect(uint32_t compositor_pid, int slot,
                                    uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    uint64_t packed = ((uint64_t)(x & 0xFFFF) << 48) | ((uint64_t)(y & 0xFFFF) << 32) |
                      ((uint64_t)(w & 0xFFFF) << 16) | (uint64_t)(h & 0xFFFF);
    uint64_t result = sys_ipc_call(compositor_pid, COMP_WM_SET_RECT, (uint64_t)slot, packed, 0);
    return (result == (uint64_t)-1) ? -1 : 0;
}

// Forward a keyboard event to a surface's input queue.
static inline int deco_wm_forward_key(uint32_t compositor_pid, int slot,
                                       uint16_t type, uint16_t code, uint32_t value) {
    uint64_t packed = ((uint64_t)type << 48) | ((uint64_t)code << 32) | (uint64_t)value;
    uint64_t result = sys_ipc_call(compositor_pid, COMP_WM_FORWARD_KEY, packed, (uint64_t)slot, 0);
    return (result == (uint64_t)-1) ? -1 : 0;
}

// Set the focused surface (for border color).
static inline int deco_wm_set_focus(uint32_t compositor_pid, int slot) {
    uint64_t result = sys_ipc_call(compositor_pid, COMP_WM_SET_FOCUS, (uint64_t)slot, 0, 0);
    return (result == (uint64_t)-1) ? -1 : 0;
}

// Close (destroy) a surface by slot.
static inline int deco_wm_close_surface(uint32_t compositor_pid, int slot) {
    uint64_t result = sys_ipc_call(compositor_pid, COMP_WM_CLOSE_SURFACE, (uint64_t)slot, 0, 0);
    return (result == (uint64_t)-1) ? -1 : 0;
}
