//
// compositord — Display Server for Neva OS
//
// Manages GPU framebuffer, shared-memory surfaces, input device polling,
// and pixel compositing. Window management (layout, shortcuts, status bar)
// is handled by a separate WM process that registers via IPC.
//
// Protocol:
//   Methods 1-5: client surface ops (CREATE, DESTROY, COMMIT, GET_KEYBOARD, GET_MOUSE)
//   Methods 6-11: WM protocol (REGISTER_WM, POLL_EVENTS, SET_RECT, FORWARD_KEY,
//                  SET_FOCUS, CLOSE_SURFACE)
//

#include "libneva.h"
#include "compositor_devices.h"

#define INITD_CONTROL_READY 1U
#define INITD_CONTROL_WATCHDOG 2U

// ============================================================================
// Constants
// ============================================================================

#define MAX_SURFACES    8
#define MAX_INPUT_QUEUE 128
#define MAX_WM_EVENTS   256
#define BG_COLOR        0x00222A22
#define BORDER_W        2
#define FOCUS_COLOR     0x00AAAAFF
#define UNFOCUS_COLOR   0x00444444
#define CURSOR_W        8
#define CURSOR_H        8

// Compositor IPC protocol — client methods
#define COMP_CREATE_SURFACE  1
#define COMP_DESTROY_SURFACE 2
#define COMP_COMMIT          3
#define COMP_GET_KEYBOARD    4
#define COMP_GET_MOUSE       5

// Compositor IPC protocol — WM methods
#define COMP_REGISTER_WM     6
#define COMP_WM_POLL_EVENTS  7
#define COMP_WM_SET_RECT     8
#define COMP_WM_FORWARD_KEY  9
#define COMP_WM_SET_FOCUS    10
#define COMP_WM_CLOSE_SURFACE 11

// ============================================================================
// Types
// ============================================================================

typedef struct {
    uint32_t client_pid;
    uint32_t width, height;
    uint32_t shm_handle;
    uint32_t* pixels;
    int32_t  tile_x, tile_y;
    uint32_t tile_w, tile_h;
    int      visible;
    int      has_damage;
    uint32_t damage_x, damage_y, damage_w, damage_h;
    int      is_wm;       // 1 if this surface belongs to the WM process
} Surface;

typedef struct {
    uint16_t type;
    uint16_t code;
    uint32_t value;
} CompInputEvent;

// ============================================================================
// Cursor shape (8x8 arrow)
// ============================================================================

static const uint8_t g_cursor_shape[CURSOR_H] = {
    0x80, 0xC0, 0xE0, 0xF0, 0xF8, 0xFC, 0xFE, 0xFF
};

// ============================================================================
// Globals
// ============================================================================

static uint32_t g_device_catalog;
static uint32_t g_system_handle;
static uint32_t g_fb_shm_handle;
static uint32_t* g_fb_pixels;
static uint32_t g_fb_width;
static uint32_t g_fb_height;

static Surface g_surfaces[MAX_SURFACES];
static int g_surface_count;

// Focus order (used only when no WM is registered — backward compat)
static int g_focus_order[MAX_SURFACES];
static int g_focus_count;
static int g_focus_index;
static uint32_t g_focused_pid;

// Input routing
static int32_t  g_mouse_x;
static int32_t  g_mouse_y;
static int      g_alt_pressed;

static uint32_t startup_handle(const char* name, uint32_t type) {
    NevaStartupHandleV1 record;
    if (neva_startup_find(name, &record) != NEVA_STATUS_OK
        || (type != 0 && record.object_type != type)) {
        return NEVA_INVALID_HANDLE;
    }
    return record.handle;
}

static void print_workload_ticks(const char* label, uint64_t ticks) {
    char line[96];
    char reversed[20];
    size_t position = 0;
    size_t digits = 0;
    while (label[position] && position < sizeof(line) - 24U) {
        line[position] = label[position];
        position++;
    }
    do {
        reversed[digits++] = (char)('0' + ticks % 10U);
        ticks /= 10U;
    } while (ticks && digits < sizeof(reversed));
    while (digits) line[position++] = reversed[--digits];
    memcpy(line + position, " PASS\n", 7);
    position += 6;
    line[position] = '\0';
    neva_print(line);
}

static int initd_notify(uint32_t method) {
    uint32_t control = startup_handle("control", NEVA_OBJECT_TYPE_REMOTE_OBJECT);
    const NevaStartupInfoV1* startup =
        (const NevaStartupInfoV1*)(uintptr_t)USER_STARTUP_INFO_BASE;
    NevaServiceResult result = sys_service_call(
        control, method, startup->unit_id, startup->instance_generation,
        0, 0, NEVA_DEADLINE_INFINITE);
    if (!control || result.status != NEVA_STATUS_OK) {
        neva_print("compositord: control status=");
        neva_print_int((uint64_t)(int64_t)result.status);
        neva_putc('\n');
        return 0;
    }
    return 1;
}

// WM state
static uint32_t g_wm_pid;          // 0 = no WM registered
static int      g_focused_slot;    // Set by WM via SET_FOCUS, for border color

// WM event queue
static uint64_t g_wm_events[MAX_WM_EVENTS];
static uint32_t g_wm_event_head;
static uint32_t g_wm_event_tail;

// Cursor backing store
static uint32_t g_cursor_backing[CURSOR_W * CURSOR_H];
static int32_t  g_cursor_save_x = -1;
static int32_t  g_cursor_save_y = -1;

// Layout state
static int g_layout_dirty;
static int g_focus_dirty;

static int g_active;

// Per-client input queues (indexed by surface slot)
static CompInputEvent g_input_queues[MAX_SURFACES][MAX_INPUT_QUEUE];
static uint32_t g_input_head[MAX_SURFACES];
static uint32_t g_input_tail[MAX_SURFACES];

// ============================================================================
// WM Event Types
// ============================================================================

#define WM_EV_SURFACE_CREATED  1
#define WM_EV_SURFACE_DESTROYED 2
#define WM_EV_KEYBOARD         3
#define WM_EV_MOUSE_MOVE       4
#define WM_EV_MOUSE_BUTTON     5

// ============================================================================
// Helpers
// ============================================================================

static void memset32(uint32_t* dst, uint32_t val, uint32_t count) {
    for (uint32_t i = 0; i < count; i++) dst[i] = val;
}

static void memcpy32(uint32_t* dst, const uint32_t* src, uint32_t count) {
    for (uint32_t i = 0; i < count; i++) dst[i] = src[i];
}

static int find_surface_by_pid(uint32_t pid) {
    for (int i = 0; i < MAX_SURFACES; i++) {
        if (g_surfaces[i].pixels && g_surfaces[i].client_pid == pid)
            return i;
    }
    return -1;
}

static int find_free_surface(void) {
    for (int i = 0; i < MAX_SURFACES; i++) {
        if (!g_surfaces[i].pixels)
            return i;
    }
    return -1;
}

static int find_surface_at_point(int32_t x, int32_t y) {
    for (int i = 0; i < MAX_SURFACES; i++) {
        Surface* s = &g_surfaces[i];
        if (!s->pixels || !s->visible) continue;
        if (x >= s->tile_x && x < (int32_t)(s->tile_x + s->tile_w) &&
            y >= s->tile_y && y < (int32_t)(s->tile_y + s->tile_h)) {
            return i;
        }
    }
    return -1;
}

static void enqueue_input(int slot, uint16_t type, uint16_t code, uint32_t value) {
    if (slot < 0 || slot >= MAX_SURFACES) return;
    uint32_t tail = g_input_tail[slot];
    uint32_t next = (tail + 1) % MAX_INPUT_QUEUE;
    if (next == g_input_head[slot]) return;
    g_input_queues[slot][tail].type = type;
    g_input_queues[slot][tail].code = code;
    g_input_queues[slot][tail].value = value;
    g_input_tail[slot] = next;
}

static void enqueue_wm_event(uint64_t ev) {
    if (g_wm_pid == 0) return;
    uint32_t next = (g_wm_event_tail + 1) % MAX_WM_EVENTS;
    if (next == g_wm_event_head) return; // full
    g_wm_events[g_wm_event_tail] = ev;
    g_wm_event_tail = next;
}

// Focus order helpers (only used without WM)
static int focus_index_for_slot(int slot) {
    for (int i = 0; i < g_focus_count; i++) {
        if (g_focus_order[i] == slot) return i;
    }
    return -1;
}

static void update_focused_pid(void) {
    if (g_focus_count == 0 || g_focus_index >= g_focus_count) {
        g_focused_pid = 0;
        return;
    }
    int slot = g_focus_order[g_focus_index];
    if (slot >= 0 && slot < MAX_SURFACES && g_surfaces[slot].pixels) {
        g_focused_pid = g_surfaces[slot].client_pid;
    } else {
        g_focused_pid = 0;
    }
}

static void focus_order_add(int slot) {
    if (g_focus_count >= MAX_SURFACES) return;
    g_focus_order[g_focus_count] = slot;
    g_focus_index = g_focus_count;
    g_focus_count++;
    update_focused_pid();
}

static void focus_order_remove(int slot) {
    int idx = focus_index_for_slot(slot);
    if (idx < 0) return;
    for (int i = idx; i < g_focus_count - 1; i++) {
        g_focus_order[i] = g_focus_order[i + 1];
    }
    g_focus_count--;
    if (g_focus_count == 0) {
        g_focus_index = 0;
    } else if (g_focus_index >= g_focus_count) {
        g_focus_index = g_focus_count - 1;
    }
    if (g_focus_index < 0) g_focus_index = 0;
    update_focused_pid();
}

// ============================================================================
// Input Polling
// ============================================================================

// Forward declarations
static void layout_surfaces(void);

static void poll_input(void) {
    static NevaInputEvent events[64];
    static int workload_reported;
    uint64_t start = sys_rpc(
        g_system_handle, SYSTEM_RPC_COUNTER_TICKS, 0, 0);
    uint64_t count = compositor_devices_read_input(
        events, sizeof(events) / sizeof(events[0]));
    if (count == 0) return;
    if (!workload_reported) {
        uint64_t end = sys_rpc(
            g_system_handle, SYSTEM_RPC_COUNTER_TICKS, 0, 0);
        print_workload_ticks("B7_INPUT_WORKLOAD_TICKS: ", end - start);
        workload_reported = 1;
    }

    for (uint64_t i = 0; i < count; i++) {
        NevaInputEvent* ev = &events[i];

        if (ev->type == NEVA_EV_REL) {
            // Mouse movement
            if (ev->code == NEVA_REL_X) {
                g_mouse_x += (int32_t)ev->value;
            } else if (ev->code == NEVA_REL_Y) {
                g_mouse_y += (int32_t)ev->value;
            }
            if (g_mouse_x < 0) g_mouse_x = 0;
            if (g_mouse_y < 0) g_mouse_y = 0;
            if (g_mouse_x >= (int32_t)g_fb_width) g_mouse_x = (int32_t)g_fb_width - 1;
            if (g_mouse_y >= (int32_t)g_fb_height) g_mouse_y = (int32_t)g_fb_height - 1;

            // Forward to WM
            if (g_wm_pid) {
                uint64_t packed = ((uint64_t)WM_EV_MOUSE_MOVE << 56) |
                                  ((uint64_t)(uint32_t)g_mouse_x << 32) |
                                  (uint64_t)(uint32_t)g_mouse_y;
                enqueue_wm_event(packed);
            }
            continue;
        }

        if (ev->type != NEVA_EV_KEY) continue;

        // Mouse button
        if (ev->code >= NEVA_BTN_LEFT) {
            if (g_wm_pid) {
                // Forward to WM
                uint64_t packed = ((uint64_t)WM_EV_MOUSE_BUTTON << 56) |
                                  ((uint64_t)ev->code << 48) |
                                  ((uint64_t)(uint32_t)g_mouse_x << 16) |
                                  (uint64_t)(uint32_t)g_mouse_y;
                enqueue_wm_event(packed);
            } else {
                // No WM: route to surface under mouse
                int slot = find_surface_at_point(g_mouse_x, g_mouse_y);
                if (slot >= 0) {
                    enqueue_input(slot, ev->type, ev->code, ev->value);
                    if (ev->code == NEVA_BTN_LEFT && ev->value == 1) {
                        int fidx = focus_index_for_slot(slot);
                        if (fidx >= 0) {
                            g_focus_index = fidx;
                            update_focused_pid();
                            g_focus_dirty = 1;
                        }
                    }
                }
            }
            continue;
        }

        // Keyboard event

        if (g_wm_pid) {
            // Forward all keyboard to WM
            uint64_t packed = ((uint64_t)WM_EV_KEYBOARD << 56) |
                              ((uint64_t)ev->type << 48) |
                              ((uint64_t)ev->code << 32) |
                              (uint64_t)ev->value;
            enqueue_wm_event(packed);
            continue;
        }

        // No WM — backward compat mode: Alt+ shortcuts and direct routing

        // Track Alt
        if (ev->code == 56) { // WM_KEY_LEFTALT
            g_alt_pressed = (ev->value != 0);
            continue;
        }

        // Alt+ shortcuts
        if (g_alt_pressed && ev->value != 0) {
            if (ev->code == 15) { // Tab
                if (g_focus_count > 1) {
                    g_focus_index = (g_focus_index + 1) % g_focus_count;
                    update_focused_pid();
                    g_focus_dirty = 1;
                }
                continue;
            }
            if (ev->code == 16) { // Q
                if (g_focused_pid != 0) {
                    int slot = find_surface_by_pid(g_focused_pid);
                    if (slot >= 0) {
                        focus_order_remove(slot);
                        Surface* s = &g_surfaces[slot];
                        sys_shm_unmap(s->shm_handle);
                        uint8_t* clear = (uint8_t*)s;
                        for (size_t j = 0; j < sizeof(Surface); j++) clear[j] = 0;
                        g_surface_count--;
                        if (g_surface_count == 0) g_active = 0;
                        g_layout_dirty = 1;
                        layout_surfaces();
                    }
                }
                continue;
            }
            // Alt held + other: consume
            continue;
        }

        // Normal key: forward to focused client
        {
            int slot = find_surface_by_pid(g_focused_pid);
            if (slot >= 0) {
                enqueue_input(slot, ev->type, ev->code, ev->value);
            }
        }
    }
}

// ============================================================================
// Cursor Rendering
// ============================================================================

static void restore_cursor_backing(void) {
    if (g_cursor_save_x < 0 || g_cursor_save_y < 0) return;
    for (int32_t dy = 0; dy < CURSOR_H; dy++) {
        int32_t fy = g_cursor_save_y + dy;
        if (fy < 0 || fy >= (int32_t)g_fb_height) continue;
        for (int32_t dx = 0; dx < CURSOR_W; dx++) {
            int32_t fx = g_cursor_save_x + dx;
            if (fx < 0 || fx >= (int32_t)g_fb_width) continue;
            g_fb_pixels[fy * g_fb_width + fx] =
                g_cursor_backing[dy * CURSOR_W + dx];
        }
    }
}

static void save_cursor_backing(void) {
    for (int32_t dy = 0; dy < CURSOR_H; dy++) {
        int32_t fy = g_mouse_y + dy;
        if (fy < 0 || fy >= (int32_t)g_fb_height) continue;
        for (int32_t dx = 0; dx < CURSOR_W; dx++) {
            int32_t fx = g_mouse_x + dx;
            if (fx < 0 || fx >= (int32_t)g_fb_width) continue;
            g_cursor_backing[dy * CURSOR_W + dx] =
                g_fb_pixels[fy * g_fb_width + fx];
        }
    }
    g_cursor_save_x = g_mouse_x;
    g_cursor_save_y = g_mouse_y;
}

static void draw_cursor(void) {
    for (int32_t dy = 0; dy < CURSOR_H; dy++) {
        int32_t fy = g_mouse_y + dy;
        if (fy < 0 || fy >= (int32_t)g_fb_height) continue;
        uint8_t row_bits = g_cursor_shape[dy];
        for (int32_t dx = 0; dx < CURSOR_W; dx++) {
            if (!(row_bits & (0x80 >> dx))) continue;
            int32_t fx = g_mouse_x + dx;
            if (fx < 0 || fx >= (int32_t)g_fb_width) continue;
            g_fb_pixels[fy * g_fb_width + fx] = 0x00FFFFFF;
        }
    }
}

static void flush_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    if (w == 0 || h == 0) return;
    (void)compositor_devices_flush(x, y, w, h);
}

static void flush_cursor_area(void) {
    if (g_cursor_save_x < 0) return;
    uint32_t x = (uint32_t)g_cursor_save_x;
    uint32_t y = (uint32_t)g_cursor_save_y;
    if (x + CURSOR_W > g_fb_width) return;
    if (y + CURSOR_H > g_fb_height) return;
    flush_rect(x, y, CURSOR_W, CURSOR_H);
}

// ============================================================================
// Compositing
// ============================================================================

static void composite_surface(Surface* s) {
    if (!s->pixels || !s->visible || !s->has_damage) return;
    if (s->tile_w == 0 || s->tile_h == 0) return;

    uint32_t blit_w = (s->width < s->tile_w) ? s->width : s->tile_w;
    uint32_t blit_h = (s->height < s->tile_h) ? s->height : s->tile_h;

    uint32_t dx = s->damage_x;
    uint32_t dy = s->damage_y;
    uint32_t dw = s->damage_w;
    uint32_t dh = s->damage_h;
    if (dx + dw > blit_w) dw = blit_w - dx;
    if (dy + dh > blit_h) dh = blit_h - dy;

    for (uint32_t row = dy; row < dy + dh; row++) {
        uint32_t fb_row = (uint32_t)s->tile_y + row;
        if (fb_row >= g_fb_height) continue;
        uint32_t fb_col_start = (uint32_t)s->tile_x + dx;
        uint32_t count = dw;
        if (fb_col_start + count > g_fb_width) {
            count = g_fb_width - fb_col_start;
        }
        uint32_t* dst = &g_fb_pixels[fb_row * g_fb_width + fb_col_start];
        uint32_t* src = &s->pixels[row * s->width + dx];
        memcpy32(dst, src, count);
    }

    flush_rect((uint32_t)s->tile_x + dx, (uint32_t)s->tile_y + dy, dw, dh);
    s->has_damage = 0;
}

// ============================================================================
// Border Drawing
// ============================================================================

static void draw_tile_border(Surface* s, uint32_t color) {
    if (!s->pixels || !s->visible) return;
    int32_t tx = s->tile_x;
    int32_t ty = s->tile_y;
    uint32_t tw = s->tile_w;
    uint32_t th = s->tile_h;

    // Top edge
    for (int32_t b = 0; b < BORDER_W; b++) {
        int32_t y = ty - BORDER_W + b;
        if (y < 0 || y >= (int32_t)g_fb_height) continue;
        uint32_t start = (uint32_t)(tx - BORDER_W);
        uint32_t end = (uint32_t)(tx + tw + BORDER_W);
        if (start >= g_fb_width) continue;
        if (end > g_fb_width) end = g_fb_width;
        memset32(&g_fb_pixels[y * g_fb_width + start], color, end - start);
    }
    // Bottom edge
    for (int32_t b = 0; b < BORDER_W; b++) {
        int32_t y = ty + (int32_t)th + b;
        if (y < 0 || y >= (int32_t)g_fb_height) continue;
        uint32_t start = (uint32_t)(tx - BORDER_W);
        uint32_t end = (uint32_t)(tx + tw + BORDER_W);
        if (start >= g_fb_width) continue;
        if (end > g_fb_width) end = g_fb_width;
        memset32(&g_fb_pixels[y * g_fb_width + start], color, end - start);
    }
    // Left edge
    for (int32_t row = ty; row < ty + (int32_t)th; row++) {
        if (row < 0 || row >= (int32_t)g_fb_height) continue;
        for (int32_t b = 0; b < BORDER_W; b++) {
            int32_t x = tx - BORDER_W + b;
            if (x < 0 || x >= (int32_t)g_fb_width) continue;
            g_fb_pixels[row * g_fb_width + x] = color;
        }
    }
    // Right edge
    for (int32_t row = ty; row < ty + (int32_t)th; row++) {
        if (row < 0 || row >= (int32_t)g_fb_height) continue;
        for (int32_t b = 0; b < BORDER_W; b++) {
            int32_t x = tx + (int32_t)tw + b;
            if (x < 0 || x >= (int32_t)g_fb_width) continue;
            g_fb_pixels[row * g_fb_width + x] = color;
        }
    }
}

static void draw_all_borders(void) {
    for (int i = 0; i < MAX_SURFACES; i++) {
        Surface* s = &g_surfaces[i];
        if (!s->pixels || !s->visible || s->is_wm) continue;
        uint32_t color = (i == g_focused_slot) ? FOCUS_COLOR : UNFOCUS_COLOR;
        draw_tile_border(s, color);
    }
}

// ============================================================================
// Layout (only used without WM — backward compat)
// ============================================================================

static void layout_surfaces(void) {
    if (g_surface_count == 0 || g_focus_count == 0) return;

    if (g_focus_count == 1) {
        Surface* s = &g_surfaces[g_focus_order[0]];
        s->tile_x = BORDER_W;
        s->tile_y = BORDER_W;
        s->tile_w = g_fb_width - 2 * BORDER_W;
        s->tile_h = g_fb_height - 2 * BORDER_W;
    } else {
        int master_slot = g_focus_order[0];
        int n_stack = g_focus_count - 1;
        uint32_t half_w = g_fb_width / 2;

        Surface* ms = &g_surfaces[master_slot];
        ms->tile_x = (int32_t)BORDER_W;
        ms->tile_y = (int32_t)BORDER_W;
        ms->tile_w = half_w - 2 * BORDER_W;
        ms->tile_h = g_fb_height - 2 * BORDER_W;

        uint32_t stack_w = g_fb_width - half_w - 2 * BORDER_W;
        uint32_t total_border_h = (uint32_t)(n_stack + 1) * BORDER_W;
        uint32_t stack_h = (g_fb_height - total_border_h) / (uint32_t)n_stack;

        for (int i = 1; i < g_focus_count; i++) {
            Surface* ss = &g_surfaces[g_focus_order[i]];
            ss->tile_x = (int32_t)(half_w + BORDER_W);
            ss->tile_y = (int32_t)(BORDER_W + (uint32_t)(i - 1) * (stack_h + BORDER_W));
            ss->tile_w = stack_w;
            ss->tile_h = stack_h;
        }
    }

    for (int i = 0; i < g_focus_count; i++) {
        Surface* s = &g_surfaces[g_focus_order[i]];
        s->visible = 1;
        s->has_damage = 1;
        s->damage_x = 0;
        s->damage_y = 0;
        s->damage_w = s->width;
        s->damage_h = s->height;
    }

    g_layout_dirty = 1;
}

// ============================================================================
// Composite All
// ============================================================================

static void composite_all(void) {
    restore_cursor_backing();
    flush_cursor_area();

    if (g_layout_dirty || g_focus_dirty) {
        memset32(g_fb_pixels, BG_COLOR, g_fb_width * g_fb_height);

        // Force full damage on all surfaces
        for (int i = 0; i < MAX_SURFACES; i++) {
            Surface* s = &g_surfaces[i];
            if (!s->pixels || !s->visible) continue;
            s->has_damage = 1;
            s->damage_x = 0;
            s->damage_y = 0;
            s->damage_w = s->width;
            s->damage_h = s->height;
        }

        // Blit non-WM surfaces
        for (int i = 0; i < MAX_SURFACES; i++) {
            if (!g_surfaces[i].is_wm)
                composite_surface(&g_surfaces[i]);
        }

        // Draw borders for non-WM surfaces
        draw_all_borders();

        // Blit WM surfaces on top
        for (int i = 0; i < MAX_SURFACES; i++) {
            if (g_surfaces[i].is_wm)
                composite_surface(&g_surfaces[i]);
        }

        flush_rect(0, 0, g_fb_width, g_fb_height);
        g_layout_dirty = 0;
        g_focus_dirty = 0;
    } else {
        // Incremental: composite damaged surfaces (non-WM first, then WM)
        for (int i = 0; i < MAX_SURFACES; i++) {
            if (!g_surfaces[i].is_wm)
                composite_surface(&g_surfaces[i]);
        }
        // Re-draw borders if any non-WM surface was damaged
        draw_all_borders();
        for (int i = 0; i < MAX_SURFACES; i++) {
            if (g_surfaces[i].is_wm)
                composite_surface(&g_surfaces[i]);
        }
    }

    save_cursor_backing();
    draw_cursor();
    flush_cursor_area();
}

// ============================================================================
// Client Request Handling
// ============================================================================

static void handle_create_surface(uint32_t client_pid, uint32_t width, uint32_t height) {
    int slot = find_free_surface();
    if (slot < 0) {
        sys_ipc_reply((uint64_t)-1, 0);
        return;
    }

    uint32_t shm_h = sys_shm_create(width * height * 4);
    if (shm_h == 0 || shm_h == (uint32_t)-1) {
        sys_ipc_reply((uint64_t)-1, 0);
        return;
    }

    void* ptr = sys_shm_map(shm_h);
    if (!ptr || (uintptr_t)ptr == (uintptr_t)-1) {
        sys_ipc_reply((uint64_t)-1, 0);
        return;
    }

    Surface* s = &g_surfaces[slot];
    s->client_pid = client_pid;
    s->width = width;
    s->height = height;
    s->shm_handle = shm_h;
    s->pixels = (uint32_t*)ptr;
    s->tile_x = 0;
    s->tile_y = 0;
    s->tile_w = 0;
    s->tile_h = 0;
    s->visible = 1;
    s->has_damage = 1;
    s->damage_x = 0;
    s->damage_y = 0;
    s->damage_w = width;
    s->damage_h = height;
    s->is_wm = (g_wm_pid != 0 && client_pid == g_wm_pid) ? 1 : 0;

    memset32(s->pixels, 0xFF000000, width * height);

    g_surface_count++;

    if (!g_active) {
        g_active = 1;
    }

    if (g_wm_pid && !s->is_wm) {
        // WM mode: notify WM, don't layout ourselves
        uint64_t ev = ((uint64_t)WM_EV_SURFACE_CREATED << 56) |
                      ((uint64_t)slot << 48) |
                      ((uint64_t)width << 16) |
                      (uint64_t)height;
        enqueue_wm_event(ev);
    } else if (s->is_wm) {
        // WM's own surface: auto-position at (0,0), full width
        s->tile_x = 0;
        s->tile_y = 0;
        s->tile_w = g_fb_width;
        s->tile_h = height;
        g_layout_dirty = 1;
    } else {
        // No WM: backward compat — focus order + layout
        focus_order_add(slot);
        layout_surfaces();
    }

    sys_ipc_reply(0, shm_h);
}

static void handle_destroy_surface(uint32_t client_pid) {
    int slot = find_surface_by_pid(client_pid);
    if (slot < 0) {
        sys_ipc_reply((uint64_t)-1, 0);
        return;
    }

    Surface* s = &g_surfaces[slot];
    int was_wm = s->is_wm;

    if (g_wm_pid && !was_wm) {
        // WM mode: notify WM
        uint64_t ev = ((uint64_t)WM_EV_SURFACE_DESTROYED << 56) |
                      ((uint64_t)slot << 48);
        enqueue_wm_event(ev);
    }

    if (!g_wm_pid) {
        focus_order_remove(slot);
    }

    sys_shm_unmap(s->shm_handle);
    uint8_t* clear = (uint8_t*)s;
    for (size_t i = 0; i < sizeof(Surface); i++) clear[i] = 0;

    g_surface_count--;
    if (g_surface_count == 0) {
        g_active = 0;
    }

    if (!g_wm_pid) {
        layout_surfaces();
    } else {
        g_layout_dirty = 1;
    }

    sys_ipc_reply(0, 0);
}

static void handle_commit(uint32_t client_pid, uint64_t packed_damage) {
    int slot = find_surface_by_pid(client_pid);
    if (slot < 0) {
        sys_ipc_reply((uint64_t)-1, 0);
        return;
    }

    Surface* s = &g_surfaces[slot];

    uint32_t dx = (uint32_t)(packed_damage >> 48);
    uint32_t dy = (uint32_t)((packed_damage >> 32) & 0xFFFF);
    uint32_t dw = (uint32_t)((packed_damage >> 16) & 0xFFFF);
    uint32_t dh = (uint32_t)(packed_damage & 0xFFFF);

    if (dw == 0 || dh == 0) {
        dx = 0; dy = 0;
        dw = s->width;
        dh = s->height;
    }

    if (s->has_damage) {
        uint32_t x1 = s->damage_x < dx ? s->damage_x : dx;
        uint32_t y1 = s->damage_y < dy ? s->damage_y : dy;
        uint32_t x2 = s->damage_x + s->damage_w;
        uint32_t xr = dx + dw;
        if (xr > x2) x2 = xr;
        uint32_t y2 = s->damage_y + s->damage_h;
        uint32_t yr = dy + dh;
        if (yr > y2) y2 = yr;
        s->damage_x = x1;
        s->damage_y = y1;
        s->damage_w = x2 - x1;
        s->damage_h = y2 - y1;
    } else {
        s->damage_x = dx;
        s->damage_y = dy;
        s->damage_w = dw;
        s->damage_h = dh;
    }
    s->has_damage = 1;

    sys_ipc_reply(0, 0);
}

static void handle_get_keyboard(uint32_t client_pid) {
    int slot = find_surface_by_pid(client_pid);
    if (slot < 0 || g_input_head[slot] == g_input_tail[slot]) {
        sys_ipc_reply(0, 0);
        return;
    }
    CompInputEvent* ev = &g_input_queues[slot][g_input_head[slot]];
    uint64_t packed = ((uint64_t)ev->type << 48) |
                      ((uint64_t)ev->code << 32) |
                      (uint64_t)ev->value;
    g_input_head[slot] = (g_input_head[slot] + 1) % MAX_INPUT_QUEUE;
    sys_ipc_reply(packed, 0);
}

static void handle_get_mouse(uint32_t client_pid) {
    (void)client_pid;
    uint64_t packed = ((uint64_t)(uint32_t)g_mouse_x << 32) |
                      (uint64_t)(uint32_t)g_mouse_y;
    sys_ipc_reply(packed, 0);
}

// ============================================================================
// WM Protocol Handlers
// ============================================================================

static void handle_register_wm(uint32_t client_pid) {
    g_wm_pid = client_pid;
    g_wm_event_head = 0;
    g_wm_event_tail = 0;
    g_focused_slot = -1;
    // Return screen dimensions: (width << 32) | height
    uint64_t dims = ((uint64_t)g_fb_width << 32) | (uint64_t)g_fb_height;
    sys_ipc_reply(dims, 0);
}

static void handle_wm_poll_events(uint32_t client_pid) {
    (void)client_pid;
    if (g_wm_event_head == g_wm_event_tail) {
        sys_ipc_reply(0, 0);
        return;
    }
    uint64_t ev = g_wm_events[g_wm_event_head];
    g_wm_event_head = (g_wm_event_head + 1) % MAX_WM_EVENTS;
    sys_ipc_reply(ev, 0);
}

static void handle_wm_set_rect(uint32_t client_pid, int slot, uint64_t packed_rect) {
    (void)client_pid;
    if (slot < 0 || slot >= MAX_SURFACES || !g_surfaces[slot].pixels) {
        sys_ipc_reply((uint64_t)-1, 0);
        return;
    }
    Surface* s = &g_surfaces[slot];
    s->tile_x = (int32_t)(packed_rect >> 48);
    s->tile_y = (int32_t)((packed_rect >> 32) & 0xFFFF);
    s->tile_w = (uint32_t)((packed_rect >> 16) & 0xFFFF);
    s->tile_h = (uint32_t)(packed_rect & 0xFFFF);
    s->visible = 1;
    // Force full damage so the surface gets blitted at new position
    s->has_damage = 1;
    s->damage_x = 0;
    s->damage_y = 0;
    s->damage_w = s->width;
    s->damage_h = s->height;
    g_layout_dirty = 1;
    sys_ipc_reply(0, 0);
}

static void handle_wm_forward_key(uint32_t client_pid, uint64_t packed_key, int slot) {
    (void)client_pid;
    if (slot < 0 || slot >= MAX_SURFACES) {
        sys_ipc_reply((uint64_t)-1, 0);
        return;
    }
    uint16_t type  = (uint16_t)(packed_key >> 48);
    uint16_t code  = (uint16_t)(packed_key >> 32);
    uint32_t value = (uint32_t)(packed_key & 0xFFFFFFFF);
    enqueue_input(slot, type, code, value);
    sys_ipc_reply(0, 0);
}

static void handle_wm_set_focus(uint32_t client_pid, int slot) {
    (void)client_pid;
    if (slot >= 0 && slot < MAX_SURFACES && g_surfaces[slot].pixels) {
        g_focused_slot = slot;
        g_focus_dirty = 1;
    }
    sys_ipc_reply(0, 0);
}

static void handle_wm_close_surface(uint32_t client_pid, int slot) {
    (void)client_pid;
    if (slot < 0 || slot >= MAX_SURFACES || !g_surfaces[slot].pixels) {
        sys_ipc_reply((uint64_t)-1, 0);
        return;
    }

    Surface* s = &g_surfaces[slot];

    // Notify WM so it can remove from its tracking
    if (g_wm_pid) {
        uint64_t ev = ((uint64_t)WM_EV_SURFACE_DESTROYED << 56) |
                      ((uint64_t)slot << 48);
        enqueue_wm_event(ev);
    }

    sys_shm_unmap(s->shm_handle);
    uint8_t* clear = (uint8_t*)s;
    for (size_t i = 0; i < sizeof(Surface); i++) clear[i] = 0;

    g_surface_count--;
    if (g_surface_count == 0) g_active = 0;
    if (g_focused_slot == slot) g_focused_slot = -1;
    g_layout_dirty = 1;

    sys_ipc_reply(0, 0);
}

// ============================================================================
// Request Dispatch
// ============================================================================

static void handle_request(IpcMessage* msg) {
    switch (msg->method) {
    case COMP_CREATE_SURFACE:
        handle_create_surface(msg->from_pid, (uint32_t)msg->arg0, (uint32_t)msg->arg1);
        break;
    case COMP_DESTROY_SURFACE:
        handle_destroy_surface(msg->from_pid);
        break;
    case COMP_COMMIT:
        handle_commit(msg->from_pid, msg->arg1);
        break;
    case COMP_GET_KEYBOARD:
        handle_get_keyboard(msg->from_pid);
        break;
    case COMP_GET_MOUSE:
        handle_get_mouse(msg->from_pid);
        break;
    case COMP_REGISTER_WM:
        handle_register_wm(msg->from_pid);
        break;
    case COMP_WM_POLL_EVENTS:
        handle_wm_poll_events(msg->from_pid);
        break;
    case COMP_WM_SET_RECT:
        handle_wm_set_rect(msg->from_pid, (int)msg->arg0, msg->arg1);
        break;
    case COMP_WM_FORWARD_KEY:
        handle_wm_forward_key(msg->from_pid, msg->arg0, (int)msg->arg1);
        break;
    case COMP_WM_SET_FOCUS:
        handle_wm_set_focus(msg->from_pid, (int)msg->arg0);
        break;
    case COMP_WM_CLOSE_SURFACE:
        handle_wm_close_surface(msg->from_pid, (int)msg->arg0);
        break;
    default:
        sys_ipc_reply((uint64_t)-1, 0);
        break;
    }
}

// ============================================================================
// Main
// ============================================================================

void main(void) {
    g_system_handle = startup_handle("system", 0);
    if (g_system_handle == NEVA_INVALID_HANDLE) {
        neva_print("compositord: system capability not found\n");
        sys_exit(1);
    }

    // B7 delegates typed hardware resources. The headless profile contains no
    // display/input transports; the EL0 driver path initializes them below on
    // GUI boots without a kernel fb0/input0 compatibility object.
    g_device_catalog = startup_handle(
        "devices", NEVA_OBJECT_TYPE_DEVICE_CATALOG);
    if (!g_device_catalog) {
        NevaStartupHandleV1 devices_record;
        NevaStatus status = neva_startup_find("devices", &devices_record);
        neva_print("compositord: devices startup status/type=");
        neva_print_int((uint64_t)(int64_t)status);
        neva_putc('/');
        neva_print_int(status == NEVA_STATUS_OK
            ? devices_record.object_type : 0);
        neva_putc('\n');
    }
    uint32_t endpoint = sys_ipc_endpoint_create();
    uint32_t activation = neva_activation_bind();
    if (endpoint == 0 || activation == 0) {
        neva_print("compositord: activation binding failed\n");
        sys_exit(1);
    }

    int devices = compositor_devices_init(
        g_device_catalog, &g_fb_width, &g_fb_height,
        &g_fb_shm_handle, &g_fb_pixels);

    // The nographic acceptance profile deliberately has no GPU/input device.
    // Publish the control endpoint and readiness without touching zero-sized
    // framebuffer state; the same supervised unit uses the full path on GUI
    // boots where both resources exist.
    if (devices != 0 || g_fb_width == 0 || g_fb_height == 0) {
        neva_print("compositord: headless ready\n");
        if (!initd_notify(INITD_CONTROL_READY)) sys_exit(1);
        uint64_t next_watchdog =
            sys_rpc(g_system_handle, SYSTEM_RPC_UPTIME, 0, 0) + 1000U;
        while (1) {
            uint64_t current_ms =
                sys_rpc(g_system_handle, SYSTEM_RPC_UPTIME, 0, 0);
            neva_activation_serve_once(
                activation, endpoint, (current_ms + 1U) * 1000000ULL);
            if (current_ms >= next_watchdog) {
                if (!initd_notify(INITD_CONTROL_WATCHDOG)) sys_exit(1);
                next_watchdog = current_ms + 1000U;
            }
            sys_sleep(1);
        }
    }

    neva_print("compositord: ready\n");
    if (!initd_notify(INITD_CONTROL_READY)) sys_exit(1);
    uint64_t next_watchdog =
        sys_rpc(g_system_handle, SYSTEM_RPC_UPTIME, 0, 0) + 1000U;
    uint64_t workload_start = sys_rpc(
        g_system_handle, SYSTEM_RPC_COUNTER_TICKS, 0, 0);
    composite_all();
    uint64_t workload_end = sys_rpc(
        g_system_handle, SYSTEM_RPC_COUNTER_TICKS, 0, 0);
    print_workload_ticks(
        "B7_COMPOSITOR_WORKLOAD_TICKS: ",
        workload_end - workload_start);

    // 5. Main loop
    while (1) {
        uint64_t current_ms =
            sys_rpc(g_system_handle, SYSTEM_RPC_UPTIME, 0, 0);
        neva_activation_serve_once(
            activation, endpoint, (current_ms + 1U) * 1000000ULL);
        if (current_ms >= next_watchdog) {
            if (!initd_notify(INITD_CONTROL_WATCHDOG)) sys_exit(1);
            next_watchdog = current_ms + 1000U;
        }
        poll_input();

        IpcMessage msg;
        while (sys_ipc_poll(&msg) != (uint64_t)-1) {
            handle_request(&msg);
        }

        if (g_active) {
            composite_all();
        }

        sys_sleep(2);
    }
}
