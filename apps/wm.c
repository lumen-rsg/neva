//
// wm — Tiling Window Manager for Neva OS
//
// Registers with the compositor as the window manager. Receives input events
// and surface lifecycle notifications via IPC. Manages master/stack tiling
// layout, keyboard shortcuts, focus, and a status bar surface.
//
// Shortcuts:
//   Alt+D      Launch app (status bar becomes prompt)
//   Alt+Tab    Cycle focus
//   Alt+Q      Close focused window
//   Alt+Enter  Swap focused with master
//

#include "libdeco.h"
#include "../adapters/font8x16.h"

// ============================================================================
// Constants
// ============================================================================

#define MAX_WM_SURFACES  8
#define BORDER_W         2
#define STATUS_BAR_H     20
#define STATUS_BG        0x001E1E2E
#define STATUS_FG        0x00CCCCCC
#define LAUNCHER_MAX     64

// Keycodes (evdev set 1)
#define KEY_LEFTALT   56
#define KEY_TAB       15
#define KEY_Q         16
#define KEY_D         32
#define KEY_ENTER     28
#define KEY_ESC        1
#define KEY_BACKSPACE 14

// ============================================================================
// Types
// ============================================================================

typedef struct {
    int slot;
    uint32_t width, height;
} WmSurface;

// ============================================================================
// Globals
// ============================================================================

static uint32_t g_comp_pid;
static uint32_t g_screen_w, g_screen_h;

// Status bar surface
static uint32_t* g_status_pixels;
static uint32_t g_status_w;

// Surface tracking
static WmSurface g_surfaces[MAX_WM_SURFACES];
static int g_surface_count;

// Focus order: ordered list of surface indices into g_surfaces[]
static int g_focus_order[MAX_WM_SURFACES];
static int g_focus_count;
static int g_focus_index;

// Layout dirty flag
static int g_layout_dirty;

// Alt modifier
static int g_alt_pressed;

// Launcher state
static int g_launcher_active;
static char g_launcher_buf[LAUNCHER_MAX];
static int g_launcher_len;

// ============================================================================
// Helpers
// ============================================================================

static void memset32(uint32_t* dst, uint32_t val, uint32_t count) {
    for (uint32_t i = 0; i < count; i++) dst[i] = val;
}

static int find_surface_by_slot(int slot) {
    for (int i = 0; i < g_surface_count; i++) {
        if (g_surfaces[i].slot == slot) return i;
    }
    return -1;
}

// ============================================================================
// Font Rendering (on status bar surface)
// ============================================================================

static void draw_char(uint32_t* fb, uint32_t fb_w, uint32_t fb_h,
                       char c, uint32_t x, uint32_t y, uint32_t fg) {
    if (c < 32 || c > 126) c = 32;
    const uint8_t* glyph = font8x16[c - 32];
    for (uint32_t row = 0; row < 16; row++) {
        uint8_t bits = glyph[row];
        uint32_t py = y + row;
        if (py >= fb_h) break;
        for (uint32_t col = 0; col < 8; col++) {
            if (bits & (0x80 >> col)) {
                uint32_t px = x + col;
                if (px < fb_w) fb[py * fb_w + px] = fg;
            }
        }
    }
}

static void draw_text(uint32_t* fb, uint32_t fb_w, uint32_t fb_h,
                       const char* s, uint32_t x, uint32_t y, uint32_t fg) {
    while (*s && x + 8 <= fb_w) {
        draw_char(fb, fb_w, fb_h, *s, x, y, fg);
        x += 8;
        s++;
    }
}

static void draw_uint(uint32_t* fb, uint32_t fb_w, uint32_t fb_h,
                       uint32_t val, uint32_t x, uint32_t y, uint32_t fg) {
    static char buf[12];
    int len = 0;
    if (val == 0) { buf[len++] = '0'; }
    else { uint32_t v = val; while (v > 0) { buf[len++] = '0' + (v % 10); v /= 10; } }
    for (int i = 0; i < len / 2; i++) { char t = buf[i]; buf[i] = buf[len-1-i]; buf[len-1-i] = t; }
    buf[len] = '\0';
    draw_text(fb, fb_w, fb_h, buf, x, y, fg);
}

// ============================================================================
// Keycode to ASCII (lowercase, for launcher input)
// ============================================================================

static char keycode_to_ascii(uint16_t code) {
    if (code >= 2 && code <= 11)  return "1234567890"[code - 2];
    if (code >= 16 && code <= 25) return "qwertyuiop"[code - 16];
    if (code >= 30 && code <= 38) return "asdfghjkl"[code - 30];
    if (code >= 44 && code <= 50) return "zxcvbnm"[code - 44];
    if (code == 57) return ' ';
    if (code == 12) return '-';
    if (code == 51) return ',';
    if (code == 52) return '.';
    if (code == 53) return '/';
    return 0;
}

// ============================================================================
// Status Bar Drawing
// ============================================================================

static void draw_status_bar(void) {
    // Clear status bar surface
    for (uint32_t y = 0; y < STATUS_BAR_H; y++) {
        memset32(&g_status_pixels[y * g_status_w], STATUS_BG, g_status_w);
    }

    if (g_launcher_active) {
        // Launcher mode: show "> typed_text_"
        draw_text(g_status_pixels, g_status_w, STATUS_BAR_H, "> ", 8, 2, STATUS_FG);
        g_launcher_buf[g_launcher_len] = '\0';
        draw_text(g_status_pixels, g_status_w, STATUS_BAR_H, g_launcher_buf, 24, 2, 0x00FFFFFF);
        // Cursor
        draw_char(g_status_pixels, g_status_w, STATUS_BAR_H, '_',
                  24 + (uint32_t)g_launcher_len * 8, 2, STATUS_FG);
    } else {
        // Normal mode: "Neva OS | Win: N | shortcuts..."
        draw_text(g_status_pixels, g_status_w, STATUS_BAR_H, "Neva OS", 8, 2, STATUS_FG);
        draw_text(g_status_pixels, g_status_w, STATUS_BAR_H, "| Win:", 9*8, 2, 0x00888888);
        draw_uint(g_status_pixels, g_status_w, STATUS_BAR_H, (uint32_t)g_surface_count, 14*8, 2, STATUS_FG);
        draw_text(g_status_pixels, g_status_w, STATUS_BAR_H,
                  "Alt+D=Launch  Alt+Tab=Focus  Alt+Q=Close  Alt+Enter=Swap",
                  g_status_w - 52*8, 2, 0x00666666);
    }
}

// ============================================================================
// Layout (master/stack tiling)
// ============================================================================

static void send_layout(void) {
    if (g_focus_count == 0) return;

    // All tiles positioned below the status bar
    uint32_t area_top = STATUS_BAR_H;

    if (g_focus_count == 1) {
        // Single surface: fullscreen (minus status bar and borders)
        int si = g_focus_order[0];
        int slot = g_surfaces[si].slot;
        deco_wm_set_rect(g_comp_pid, slot,
                         BORDER_W, area_top + BORDER_W,
                         g_screen_w - 2 * BORDER_W,
                         g_screen_h - area_top - 2 * BORDER_W);
    } else {
        // Master/stack layout
        int master_si = g_focus_order[0];
        int n_stack = g_focus_count - 1;
        uint32_t half_w = g_screen_w / 2;
        uint32_t area_h = g_screen_h - area_top;

        // Master: left half
        deco_wm_set_rect(g_comp_pid, g_surfaces[master_si].slot,
                         BORDER_W, area_top + BORDER_W,
                         half_w - 2 * BORDER_W,
                         area_h - 2 * BORDER_W);

        // Stack: right half, divided equally
        uint32_t stack_w = g_screen_w - half_w - 2 * BORDER_W;
        uint32_t total_border_h = (uint32_t)(n_stack + 1) * BORDER_W;
        uint32_t stack_h = (area_h - total_border_h) / (uint32_t)n_stack;

        for (int i = 1; i < g_focus_count; i++) {
            int si = g_focus_order[i];
            uint32_t ty = area_top + BORDER_W + (uint32_t)(i - 1) * (stack_h + BORDER_W);
            deco_wm_set_rect(g_comp_pid, g_surfaces[si].slot,
                             half_w + BORDER_W, ty,
                             stack_w, stack_h);
        }
    }

    // Set focused surface for border color
    if (g_focus_index < g_focus_count) {
        int si = g_focus_order[g_focus_index];
        deco_wm_set_focus(g_comp_pid, g_surfaces[si].slot);
    }
}

// ============================================================================
// Surface Tracking
// ============================================================================

static void surface_add(int slot, uint32_t w, uint32_t h) {
    if (g_surface_count >= MAX_WM_SURFACES) return;
    g_surfaces[g_surface_count].slot = slot;
    g_surfaces[g_surface_count].width = w;
    g_surfaces[g_surface_count].height = h;
    // Add to focus order (new surface gets focus)
    g_focus_order[g_focus_count] = g_surface_count;
    g_focus_index = g_focus_count;
    g_focus_count++;
    g_surface_count++;
    g_layout_dirty = 1;
}

static void surface_remove(int slot) {
    int si = find_surface_by_slot(slot);
    if (si < 0) return;

    // Find focus_order index for this surface index
    int fi = -1;
    for (int i = 0; i < g_focus_count; i++) {
        if (g_focus_order[i] == si) { fi = i; break; }
    }

    // Remove from g_surfaces by shifting
    for (int i = si; i < g_surface_count - 1; i++) {
        g_surfaces[i] = g_surfaces[i + 1];
    }
    g_surface_count--;

    // Rebuild focus_order: remove entry fi, renumber indices > si
    if (fi >= 0) {
        for (int i = fi; i < g_focus_count - 1; i++) {
            g_focus_order[i] = g_focus_order[i + 1];
        }
        g_focus_count--;
        // Adjust indices: any reference to old si+1..N shifts down by 1
        for (int i = 0; i < g_focus_count; i++) {
            if (g_focus_order[i] > si) g_focus_order[i]--;
        }
        if (g_focus_index >= g_focus_count) g_focus_index = g_focus_count - 1;
        if (g_focus_index < 0) g_focus_index = 0;
    }

    g_layout_dirty = 1;
}

// ============================================================================
// Keyboard Handling
// ============================================================================

static void handle_keyboard(uint16_t code, uint32_t value) {
    // Track Alt modifier
    if (code == KEY_LEFTALT) {
        g_alt_pressed = (value != 0);
        return;
    }

    // Launcher mode
    if (g_launcher_active) {
        if (value == 0) return; // ignore releases
        if (code == KEY_ESC) {
            g_launcher_active = 0;
            g_launcher_len = 0;
        } else if (code == KEY_ENTER) {
            if (g_launcher_len > 0) {
                g_launcher_buf[g_launcher_len] = '\0';
                sys_spawn(g_launcher_buf);
            }
            g_launcher_active = 0;
            g_launcher_len = 0;
        } else if (code == KEY_BACKSPACE) {
            if (g_launcher_len > 0) g_launcher_len--;
        } else {
            char c = keycode_to_ascii(code);
            if (c && g_launcher_len < LAUNCHER_MAX - 1) {
                g_launcher_buf[g_launcher_len++] = c;
            }
        }
        return;
    }

    // Alt+ shortcuts (only on key press)
    if (g_alt_pressed && value == 1) {
        if (code == KEY_D) {
            g_launcher_active = 1;
            g_launcher_len = 0;
        } else if (code == KEY_TAB) {
            if (g_focus_count > 1) {
                g_focus_index = (g_focus_index + 1) % g_focus_count;
                g_layout_dirty = 1;
            }
        } else if (code == KEY_Q) {
            if (g_focus_count > 0) {
                int si = g_focus_order[g_focus_index];
                deco_wm_close_surface(g_comp_pid, g_surfaces[si].slot);
                // SURFACE_DESTROYED event will come back and trigger removal
            }
        } else if (code == KEY_ENTER) {
            // Swap focused with master
            if (g_focus_count > 1 && g_focus_index > 0) {
                int tmp = g_focus_order[0];
                g_focus_order[0] = g_focus_order[g_focus_index];
                g_focus_order[g_focus_index] = tmp;
                g_focus_index = 0;
                g_layout_dirty = 1;
            }
        }
        return;
    }

    // Normal key: forward to focused surface
    if (g_focus_count > 0) {
        int si = g_focus_order[g_focus_index];
        deco_wm_forward_key(g_comp_pid, g_surfaces[si].slot, 0x01, code, value);
    }
}

// ============================================================================
// Main
// ============================================================================

void main(void) {
    // 1. Connect to compositor
    g_comp_pid = deco_connect();
    if (g_comp_pid == 0) {
        neva_print("wm: compositor not found\n");
        sys_exit(1);
    }

    // 2. Register as WM
    uint64_t dims = deco_register_wm(g_comp_pid);
    if (dims == 0 || dims == (uint64_t)-1) {
        neva_print("wm: failed to register\n");
        sys_exit(1);
    }
    g_screen_w = (uint32_t)(dims >> 32);
    g_screen_h = (uint32_t)(dims & 0xFFFFFFFF);

    // 3. Create status bar surface
    g_status_w = g_screen_w;
    uint32_t shm_h = deco_create_surface(g_comp_pid, g_status_w, STATUS_BAR_H, &g_status_pixels);
    if (shm_h == 0 || !g_status_pixels) {
        neva_print("wm: failed to create status bar\n");
        sys_exit(1);
    }

    neva_print("wm: ready\n");

    // 4. Main loop
    while (1) {
        // Poll events from compositor
        while (1) {
            uint64_t ev = deco_wm_poll_events(g_comp_pid);
            if (ev == 0) break;

            uint8_t ev_type = (uint8_t)(ev >> 56);
            switch (ev_type) {
            case WM_EV_SURFACE_CREATED: {
                int slot = (int)((ev >> 48) & 0xFF);
                uint32_t w = (uint32_t)((ev >> 16) & 0xFFFF);
                uint32_t h = (uint32_t)(ev & 0xFFFF);
                surface_add(slot, w, h);
                break;
            }
            case WM_EV_SURFACE_DESTROYED: {
                int slot = (int)((ev >> 48) & 0xFF);
                surface_remove(slot);
                break;
            }
            case WM_EV_KEYBOARD: {
                uint16_t type  = (uint16_t)((ev >> 48) & 0xFF);
                uint16_t code  = (uint16_t)((ev >> 32) & 0xFFFF);
                uint32_t value = (uint32_t)(ev & 0xFFFFFFFF);
                if (type == 0x01) handle_keyboard(code, value);
                break;
            }
            case WM_EV_MOUSE_MOVE:
                // Could track for click-to-focus; skip for now
                break;
            case WM_EV_MOUSE_BUTTON:
                // Could implement click-to-focus here
                break;
            }
        }

        // Send layout if dirty
        if (g_layout_dirty) {
            send_layout();
            g_layout_dirty = 0;
        }

        // Draw and commit status bar
        draw_status_bar();
        deco_commit(g_comp_pid, 0, 0, g_status_w, STATUS_BAR_H);

        sys_sleep(2);
    }
}
