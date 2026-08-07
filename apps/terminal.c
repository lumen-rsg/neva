//
// terminal — GUI Terminal Emulator for Neva OS
//
// Creates a compositor surface, sets up an IpcConsole proxy, spawns a shell,
// and renders text output from the shell while forwarding keyboard input.
//

#include "libdeco.h"
#include "../adapters/font8x16.h"

// ============================================================================
// Constants
// ============================================================================

#define TERM_MAX_COLS 120
#define TERM_MAX_ROWS 80
#define KEY_BUF_SIZE  256

#define FG_COLOR 0x00CCCCCC
#define BG_COLOR 0x001E1E2E

// Keycodes
#define KEY_BACKSPACE 14
#define KEY_ENTER     28
#define KEY_SPACE     57
#define KEY_TAB       15

// ============================================================================
// Types
// ============================================================================

typedef struct {
    uint16_t type;
    uint16_t code;
    uint32_t value;
} CompInputEvent;

// ============================================================================
// Globals
// ============================================================================

static char g_grid[TERM_MAX_ROWS][TERM_MAX_COLS];
static uint32_t g_cursor_row, g_cursor_col;
static uint32_t g_rows, g_cols;
static uint32_t g_comp_pid;
static uint32_t g_shell_pid;
static uint32_t g_surface_w, g_surface_h;
static uint32_t* g_pixels;

// Keyboard buffer for GETC replies
static char g_key_buf[KEY_BUF_SIZE];
static uint32_t g_key_head, g_key_tail;

// Grid dirty flag
static int g_grid_dirty;

// ============================================================================
// ============================================================================
// Terminal Grid Operations
// ============================================================================

static void term_clear(void) {
    for (uint32_t r = 0; r < g_rows; r++) {
        for (uint32_t c = 0; c < g_cols; c++) {
            g_grid[r][c] = ' ';
        }
    }
    g_cursor_row = 0;
    g_cursor_col = 0;
    g_grid_dirty = 1;
}

static void term_scroll(void) {
    for (uint32_t r = 0; r < g_rows - 1; r++) {
        for (uint32_t c = 0; c < g_cols; c++) {
            g_grid[r][c] = g_grid[r + 1][c];
        }
    }
    for (uint32_t c = 0; c < g_cols; c++) {
        g_grid[g_rows - 1][c] = ' ';
    }
    if (g_cursor_row > 0) g_cursor_row--;
    g_grid_dirty = 1;
}

static void term_putc(char c) {
    if (c == '\n') {
        g_cursor_col = 0;
        g_cursor_row++;
        if (g_cursor_row >= g_rows) term_scroll();
        g_grid_dirty = 1;
        return;
    }
    if (c == '\r') {
        g_cursor_col = 0;
        return;
    }
    if (c == '\b') {
        if (g_cursor_col > 0) g_cursor_col--;
        return;
    }
    if (c == '\t') {
        uint32_t next = (g_cursor_col + 8) & ~7u;
        if (next >= g_cols) next = g_cols;
        while (g_cursor_col < next) {
            g_grid[g_cursor_row][g_cursor_col++] = ' ';
        }
        if (g_cursor_col >= g_cols) {
            g_cursor_col = 0;
            g_cursor_row++;
            if (g_cursor_row >= g_rows) term_scroll();
        }
        g_grid_dirty = 1;
        return;
    }
    // Printable character
    if (c >= 32 && c < 127) {
        g_grid[g_cursor_row][g_cursor_col] = c;
        g_cursor_col++;
        if (g_cursor_col >= g_cols) {
            g_cursor_col = 0;
            g_cursor_row++;
            if (g_cursor_row >= g_rows) term_scroll();
        }
        g_grid_dirty = 1;
    }
}

// ============================================================================
// Rendering
// ============================================================================

static void render_grid(void) {
    if (!g_grid_dirty || !g_pixels) return;
    g_grid_dirty = 0;

    for (uint32_t r = 0; r < g_rows; r++) {
        uint32_t base_y = r * 16;
        for (uint32_t c = 0; c < g_cols; c++) {
            char ch = g_grid[r][c];
            if (ch < 32 || ch > 126) ch = ' ';
            const uint8_t* glyph = font8x16[ch - 32];
            uint32_t base_x = c * 8;

            for (uint32_t row = 0; row < 16; row++) {
                uint8_t bits = glyph[row];
                uint32_t py = base_y + row;
                if (py >= g_surface_h) break;
                for (uint32_t col = 0; col < 8; col++) {
                    uint32_t px = base_x + col;
                    if (px >= g_surface_w) break;
                    uint32_t color = (bits & (0x80 >> col)) ? FG_COLOR : BG_COLOR;
                    g_pixels[py * g_surface_w + px] = color;
                }
            }
        }
    }

    // Draw cursor as a block
    {
        uint32_t cx = g_cursor_col * 8;
        uint32_t cy = g_cursor_row * 16;
        for (uint32_t row = 0; row < 16 && cy + row < g_surface_h; row++) {
            for (uint32_t col = 0; col < 8 && cx + col < g_surface_w; col++) {
                g_pixels[(cy + row) * g_surface_w + (cx + col)] = FG_COLOR;
            }
        }
    }
}

// ============================================================================
// Keycode to ASCII
// ============================================================================

static char keycode_to_ascii(uint16_t code) {
    if (code >= 2 && code <= 11)  return "1234567890"[code - 2];
    if (code >= 16 && code <= 25) return "qwertyuiop"[code - 16];
    if (code >= 30 && code <= 38) return "asdfghjkl"[code - 30];
    if (code >= 44 && code <= 50) return "zxcvbnm"[code - 44];
    if (code == KEY_SPACE)  return ' ';
    if (code == KEY_ENTER)  return '\n';
    if (code == KEY_BACKSPACE) return '\b';
    if (code == KEY_TAB)    return '\t';
    if (code == 12) return '-';
    if (code == 51) return ',';
    if (code == 52) return '.';
    if (code == 53) return '/';
    if (code == 39) return ';';
    if (code == 26) return '[';
    if (code == 27) return ']';
    return 0;
}

// ============================================================================
// Main
// ============================================================================

void main(void) {
    // 1. Connect to compositor
    g_comp_pid = deco_connect();
    if (g_comp_pid == 0) {
        neva_print("terminal: compositor not found\n");
        sys_exit(1);
    }

    // 2. Create surface — 640x480 gives 80x30 grid
    g_surface_w = 640;
    g_surface_h = 480;
    uint32_t shm_h = deco_create_surface(g_comp_pid, g_surface_w, g_surface_h, &g_pixels);
    if (shm_h == 0 || !g_pixels) {
        neva_print("terminal: failed to create surface\n");
        sys_exit(1);
    }

    g_cols = g_surface_w / 8;
    g_rows = g_surface_h / 16;
    if (g_cols > TERM_MAX_COLS) g_cols = TERM_MAX_COLS;
    if (g_rows > TERM_MAX_ROWS) g_rows = TERM_MAX_ROWS;

    term_clear();

    // 3. Create IPC console proxy
    int64_t console_h = sys_create_ipc_console();
    if (console_h < 0) {
        neva_print("terminal: failed to create ipc console\n");
        sys_exit(1);
    }

    // 4. Spawn shell with the IPC console as its handle 1
    g_shell_pid = (uint32_t)sys_spawn_with_console("shell", (uint32_t)console_h, NULL, 0);
    if (g_shell_pid == (uint32_t)-1 || g_shell_pid == 0) {
        neva_print("terminal: failed to spawn shell\n");
        sys_exit(1);
    }

    // 5. Main loop
    while (1) {
        // Poll IPC requests from the shell (via IpcConsole proxy)
        IpcMessage msg;
        while (sys_ipc_poll(&msg) != (uint64_t)-1) {
            if (msg.method == 2) { // CONSOLE_RPC_PRINT
                // String is in the IPC buffer at USER_IPCBUF_BASE
                const char* str = (const char*)0x07C80000; // USER_IPCBUF_BASE
                uint32_t len = (uint32_t)msg.buf_len;
                for (uint32_t i = 0; i < len && str[i]; i++) {
                    term_putc(str[i]);
                }
                sys_ipc_reply(0, 0);
            }
            else if (msg.method == 3) { // CONSOLE_RPC_GETC
                if (g_key_head != g_key_tail) {
                    char c = g_key_buf[g_key_head];
                    g_key_head = (g_key_head + 1) % KEY_BUF_SIZE;
                    sys_ipc_reply((uint64_t)(unsigned char)c, 0);
                } else {
                    sys_ipc_reply(0, 0);
                }
            }
            else if (msg.method == 1) { // CONSOLE_RPC_PUTC
                term_putc((char)msg.arg0);
                sys_ipc_reply(0, 0);
            }
            else {
                sys_ipc_reply(0, 0);
            }
        }

        // Poll keyboard from compositor
        uint64_t key = deco_get_keyboard(g_comp_pid);
        if (key != 0) {
            uint16_t type  = (uint16_t)(key >> 48);
            uint16_t code  = (uint16_t)(key >> 32);
            uint32_t value = (uint32_t)(key & 0xFFFFFFFF);
            if (type == 0x01 && value == 1) { // key press
                char c = keycode_to_ascii(code);
                if (c) {
                    g_key_buf[g_key_tail] = c;
                    g_key_tail = (g_key_tail + 1) % KEY_BUF_SIZE;
                }
            }
        }

        // Render and commit
        int dirty = g_grid_dirty;
        render_grid();
        if (dirty) {
            deco_commit(g_comp_pid, 0, 0, g_surface_w, g_surface_h);
        }

        sys_sleep(2);
    }
}
