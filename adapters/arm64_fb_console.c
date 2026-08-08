//
// Framebuffer Console for Neva OS
//
// Renders text to the virtio-gpu framebuffer via 8x16 bitmap font.
// Implements IConsole so it can be used as a drop-in for the UART console.
//

#include "console.h"
#include "input.h"
#include "debug.h"
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#include "font8x16.h"

// Forward declarations from virtio-gpu driver
extern void virtio_gpu_get_fb_info(void** fb_mem, uint32_t* width, uint32_t* height);
extern void virtio_gpu_flush_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h);
extern uint32_t* virtio_gpu_fb_pixel_ptr(uint32_t x, uint32_t y);
extern void virtio_gpu_fb_memcpy(size_t dst_offset, size_t src_offset, size_t len);
extern void virtio_gpu_fb_fill(size_t offset, uint32_t color, size_t pixel_count);

// ============================================================================
// Framebuffer Console State
// ============================================================================

typedef struct {
    IConsole   console;
    uint32_t   fb_width;
    uint32_t   fb_height;
    uint32_t   cols;
    uint32_t   rows;
    uint32_t   cursor_x;     // Column position (in characters)
    uint32_t   cursor_y;     // Row position (in characters)
    uint32_t   fg_color;     // Foreground (text) color
    uint32_t   bg_color;     // Background color
    bool       cursor_on;    // cursor block currently drawn on screen
    bool       cursor_enabled; // cursor blinking active
    uint32_t   blink_ms;     // ms counter for blink period
    bool       initialized;
} FbConsole;

static FbConsole g_fb_console;

// ============================================================================
// Pixel Helpers
// ============================================================================

// Write a pixel at (x, y) in screen coordinates.
static inline void fb_put_pixel(uint32_t x, uint32_t y, uint32_t color) {
    if (x >= g_fb_console.fb_width || y >= g_fb_console.fb_height) return;
    uint32_t* ptr = virtio_gpu_fb_pixel_ptr(x, y);
    if (ptr) *ptr = color;
}

// Read a pixel at (x, y).
static inline uint32_t fb_get_pixel(uint32_t x, uint32_t y) {
    if (x >= g_fb_console.fb_width || y >= g_fb_console.fb_height) return 0;
    uint32_t* ptr = virtio_gpu_fb_pixel_ptr(x, y);
    return ptr ? *ptr : 0;
}

// ============================================================================
// Character Rendering
// ============================================================================

static void fb_draw_char(char c, uint32_t col, uint32_t row) {
    if (c < 32 || c > 126) c = '?';

    const uint8_t* glyph = font8x16[c - 32];
    uint32_t base_x = col * 8;
    uint32_t base_y = row * 16;

    for (uint32_t scanline = 0; scanline < 16; scanline++) {
        uint8_t bits = glyph[scanline];
        for (uint32_t pixel = 0; pixel < 8; pixel++) {
            uint32_t color = (bits & 0x80) ? g_fb_console.fg_color
                                           : g_fb_console.bg_color;
            fb_put_pixel(base_x + pixel, base_y + scanline, color);
            bits <<= 1;
        }
    }
}

// ============================================================================
// Scrolling
// ============================================================================

static void fb_scroll(void) {
    uint32_t stride = g_fb_console.fb_width * 4;  // bytes per scanline
    size_t scroll_bytes = (size_t)(g_fb_console.fb_height - 16) * stride;

    // Shift all pixels up by 16 scanlines (one character row) via bulk copy
    virtio_gpu_fb_memcpy(0, stride * 16, scroll_bytes);

    // Clear the last row (16 scanlines) using page-aware fill
    size_t last_row_offset = (size_t)(g_fb_console.fb_height - 16) * stride;
    virtio_gpu_fb_fill(last_row_offset, g_fb_console.bg_color,
                       (size_t)16 * g_fb_console.fb_width);

    // Flush the entire screen — caller does NOT flush again
    virtio_gpu_flush_rect(0, 0, g_fb_console.fb_width, g_fb_console.fb_height);
}

// ============================================================================
// Cursor Blink
// ============================================================================

static void cursor_show(void) {
    if (!g_fb_console.cursor_enabled || g_fb_console.cursor_on) return;
    uint32_t x = g_fb_console.cursor_x * 8;
    uint32_t y = g_fb_console.cursor_y * 16;
    for (int r = 0; r < 16; r++)
        for (int c = 0; c < 8; c++)
            fb_put_pixel(x + c, y + r, g_fb_console.fg_color);
    virtio_gpu_flush_rect(x, y, 8, 16);
    g_fb_console.cursor_on = true;
}

static void cursor_hide(void) {
    if (!g_fb_console.cursor_on) return;
    fb_draw_char(' ', g_fb_console.cursor_x, g_fb_console.cursor_y);
    virtio_gpu_flush_rect(g_fb_console.cursor_x * 8,
                          g_fb_console.cursor_y * 16, 8, 16);
    g_fb_console.cursor_on = false;
}

void fb_console_set_cursor_enabled(int enabled) {
    if (!g_fb_console.initialized) return;
    if (!enabled && g_fb_console.cursor_on) cursor_hide();
    g_fb_console.cursor_enabled = enabled;
}

void fb_console_blink_tick(void) {
    if (!g_fb_console.cursor_enabled) return;
    if (++g_fb_console.blink_ms >= 500) {
        g_fb_console.blink_ms = 0;
        if (g_fb_console.cursor_on) cursor_hide();
        else                         cursor_show();
    }
}

// ============================================================================
// IConsole Implementation
// ============================================================================

static void fb_putc(IConsole* self, char c) {
    (void)self;
    if (!g_fb_console.initialized) return;

    cursor_hide();

    if (c == '\n') {
        g_fb_console.cursor_x = 0;
        g_fb_console.cursor_y++;
        if (g_fb_console.cursor_y >= g_fb_console.rows) {
            fb_scroll();  // already flushes full screen
            g_fb_console.cursor_y = g_fb_console.rows - 1;
        } else {
            // Flush the line that was just completed (one row up from cursor)
            uint32_t prev_row = g_fb_console.cursor_y - 1;
            virtio_gpu_flush_rect(0, prev_row * 16,
                                  g_fb_console.fb_width, 16);
        }
        return;
    }

    if (c == '\r') {
        g_fb_console.cursor_x = 0;
        return;
    }

    if (c == '\b') {
        if (g_fb_console.cursor_x > 0)
            g_fb_console.cursor_x--;
        return;
    }

    fb_draw_char(c, g_fb_console.cursor_x, g_fb_console.cursor_y);

    // Flush the 8x16 character cell to the display.
    // Each flush is 2 GPU commands (~10µs on QEMU), fine for interactive typing.
    virtio_gpu_flush_rect(g_fb_console.cursor_x * 8,
                          g_fb_console.cursor_y * 16, 8, 16);

    g_fb_console.cursor_x++;

    if (g_fb_console.cursor_x >= g_fb_console.cols) {
        g_fb_console.cursor_x = 0;
        g_fb_console.cursor_y++;
        if (g_fb_console.cursor_y >= g_fb_console.rows) {
            fb_scroll();  // already flushes full screen
            g_fb_console.cursor_y = g_fb_console.rows - 1;
        }
    }
}

static void fb_print(IConsole* self, const char* str) {
    if (!str) return;
    while (*str) {
        fb_putc(self, *str++);
    }
}

static char fb_getc(IConsole* self) {
    (void)self;
    extern IInputDevice* g_input_dev;
    if (g_input_dev) {
        return ((const IInputDeviceVTable*)g_input_dev->base.vtable)->getc(g_input_dev);
    }
    return 0;
}

// ============================================================================
// Extended Console Operations (cursor control, clear, put_at)
// ============================================================================

static void fb_set_cursor(IConsole* self, uint32_t row, uint32_t col) {
    (void)self;
    if (!g_fb_console.initialized) return;
    cursor_hide();
    if (row < g_fb_console.rows) g_fb_console.cursor_y = row;
    if (col < g_fb_console.cols) g_fb_console.cursor_x = col;
}

static uint64_t fb_get_cursor(IConsole* self) {
    (void)self;
    return ((uint64_t)g_fb_console.cursor_y << 32) | g_fb_console.cursor_x;
}

static uint64_t fb_get_size(IConsole* self) {
    (void)self;
    return ((uint64_t)g_fb_console.rows << 32) | g_fb_console.cols;
}

static void fb_clear(IConsole* self) {
    (void)self;
    if (!g_fb_console.initialized) return;
    cursor_hide();
    size_t total_pixels = (size_t)g_fb_console.fb_width * g_fb_console.fb_height;
    virtio_gpu_fb_fill(0, g_fb_console.bg_color, total_pixels);
    virtio_gpu_flush_rect(0, 0, g_fb_console.fb_width, g_fb_console.fb_height);
    g_fb_console.cursor_x = 0;
    g_fb_console.cursor_y = 0;
}

static void fb_clear_line(IConsole* self, int mode) {
    (void)self;
    if (!g_fb_console.initialized) return;
    uint32_t start_col, end_col;
    if (mode == 1) {
        start_col = 0;
        end_col = g_fb_console.cols;
    } else {
        start_col = g_fb_console.cursor_x;
        end_col = g_fb_console.cols;
    }
    for (uint32_t c = start_col; c < end_col; c++) {
        fb_draw_char(' ', c, g_fb_console.cursor_y);
    }
    if (end_col > start_col) {
        virtio_gpu_flush_rect(start_col * 8, g_fb_console.cursor_y * 16,
                              (end_col - start_col) * 8, 16);
    }
}

static void fb_put_at(IConsole* self, char c, uint32_t row, uint32_t col) {
    (void)self;
    if (!g_fb_console.initialized) return;
    if (row >= g_fb_console.rows || col >= g_fb_console.cols) return;
    if (c < 32 || c > 126) c = '?';
    fb_draw_char(c, col, row);
    virtio_gpu_flush_rect(col * 8, row * 16, 8, 16);
}

static void fb_show_cursor(IConsole* self, int visible) {
    (void)self;
    if (!g_fb_console.initialized) return;
    g_fb_console.cursor_enabled = visible;
    if (!visible) cursor_hide();
}

static const IConsoleVTable fb_console_vtable = {
    .base_vtable = {
        .rpc = NULL,
        .get_type = NULL,
        .destroy = NULL,
    },
    .putc = fb_putc,
    .print = fb_print,
    .getc = fb_getc,
    .set_cursor = fb_set_cursor,
    .get_cursor = fb_get_cursor,
    .get_size = fb_get_size,
    .clear = fb_clear,
    .clear_line = fb_clear_line,
    .put_at = fb_put_at,
    .show_cursor = fb_show_cursor,
};

// ============================================================================
// Initialization
// ============================================================================

IConsole* fb_console_init(void) {
    void* fb_mem;
    uint32_t width, height;
    virtio_gpu_get_fb_info(&fb_mem, &width, &height);

    if (!fb_mem || width == 0 || height == 0) {
        LOG_WARN0("fb_console: no framebuffer available\n");
        return NULL;
    }

    g_fb_console.fb_width = width;
    g_fb_console.fb_height = height;
    g_fb_console.cols = width / 8;
    g_fb_console.rows = height / 16;
    g_fb_console.cursor_x = 0;
    g_fb_console.cursor_y = 0;
    g_fb_console.fg_color = 0x00CCCCCC;  // Light gray
    g_fb_console.bg_color = 0x00222A22;  // Dark teal
    g_fb_console.initialized = true;
    g_fb_console.cursor_enabled = true;
    g_fb_console.cursor_on = false;
    g_fb_console.blink_ms = 0;

    object_init_typed(&g_fb_console.console.base,
                      (const INevaObjectVTable*)&fb_console_vtable,
                      NEVA_OBJECT_CONSOLE);

    LOG_INFO_U("fb_console: ", g_fb_console.cols);
    LOG_INFO_U("x", g_fb_console.rows);
    LOG_INFO0(" text mode\n");

    return &g_fb_console.console;
}
