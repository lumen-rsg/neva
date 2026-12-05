//
// apps/libc/console.c — Console and line-input wrappers
//

#include "libc_internal.h"

static uint32_t g_neva_console_event;

static uint32_t neva_console_handle(void) {
    static uint32_t handle;
    if (!handle) {
        NevaStartupHandleV1 record;
        handle = neva_startup_find("console", &record) == NEVA_STATUS_OK
            ? record.handle : 1U;
    }
    return handle;
}

static void neva_console_wait(void) {
    if (!g_neva_console_event) {
        uint64_t duplicated = sys_rpc(
            neva_console_handle(), CONSOLE_RPC_DUP_READ_EVENT, 0, 0);
        if (duplicated > 0 && duplicated <= UINT32_MAX) {
            g_neva_console_event = (uint32_t)duplicated;
        }
    }
    if (g_neva_console_event) {
        NevaStatus status = sys_event_wait(
            g_neva_console_event, NEVA_DEADLINE_INFINITE, 0);
        if (status != NEVA_STATUS_OK) {
            (void)sys_handle_close(g_neva_console_event);
            g_neva_console_event = NEVA_INVALID_HANDLE;
        }
    }
}

void neva_print(const char* s) {
    uint32_t tty = neva_tty_handle();
    if (tty) {
        NevaStatus status = neva_tty_write_bytes(tty, s, strlen(s));
        if (status == NEVA_STATUS_OK) return;
    }
    sys_rpc(neva_console_handle(), CONSOLE_RPC_PRINT, (uint64_t)s, 0);
}

void neva_println(const char* s) {
    neva_print(s);
    neva_putc('\n');
}

void neva_putc(char c) {
    uint32_t tty = neva_tty_handle();
    if (tty && neva_tty_write_bytes(tty, &c, 1) == NEVA_STATUS_OK) return;
    sys_rpc(neva_console_handle(), CONSOLE_RPC_PUTC, (uint64_t)c, 0);
}

char neva_getc(void) {
    uint32_t tty = neva_tty_handle();
    if (tty) {
        int result = neva_tty_read_byte(tty);
        return result >= 0 ? (char)result : 0;
    }
    return (char)sys_rpc(neva_console_handle(), CONSOLE_RPC_GETC, 0, 0);
}

void neva_set_cursor(uint32_t row, uint32_t col) {
    sys_rpc(neva_console_handle(), CONSOLE_RPC_SET_CURSOR,
            (uint64_t)row, (uint64_t)col);
}

uint64_t neva_get_screen_size(void) {
    return sys_rpc(neva_console_handle(), CONSOLE_RPC_GET_SIZE, 0, 0);
}

void neva_clear_screen(void) {
    sys_rpc(neva_console_handle(), CONSOLE_RPC_CLEAR, 0, 0);
}

void neva_clear_line(int mode) {
    sys_rpc(neva_console_handle(), CONSOLE_RPC_CLEAR_LINE, (uint64_t)mode, 0);
}

void neva_put_at(char c, uint32_t row, uint32_t col) {
    uint64_t packed = ((uint64_t)row << 16) | (uint64_t)col;
    sys_rpc(neva_console_handle(), CONSOLE_RPC_PUT_AT,
            (uint64_t)(unsigned char)c, packed);
}

void neva_show_cursor(int visible) {
    sys_rpc(neva_console_handle(), CONSOLE_RPC_SHOW_CURSOR,
            (uint64_t)visible, 0);
}

// Read a line with echo and backspace support. Returns length (0 = empty).
int neva_readline(char* buf, int max) {
    uint32_t tty = neva_tty_handle();
    if (tty) {
        int pos = 0;
        while (pos < max - 1) {
            int byte = neva_tty_read_byte(tty);
            if (byte == -2) return -1;
            if (byte < 0 || byte == '\n') break;
            buf[pos++] = (char)byte;
        }
        buf[pos] = '\0';
        return pos;
    }
    int pos = 0;
    while (pos < max - 1) {
        char c = neva_getc();
        if (c == 0) {
            neva_console_wait();
            continue;
        }
        if (c == '\r' || c == '\n') {
            buf[pos] = '\0';
            neva_putc('\n');
            return pos;
        }
        if ((c == '\b' || c == 127) && pos > 0) {
            pos--;
            neva_print("\b \b");
        } else if (c >= 32 && c < 127) {
            buf[pos++] = c;
            neva_putc(c);
        }
    }
    buf[pos] = '\0';
    return pos;
}

// Read line with masked echo (for password input)
int neva_readline_mask(char* buf, int max, char mask) {
    int pos = 0;
    while (pos < max - 1) {
        char c = neva_getc();
        if (c == 0) {
            neva_console_wait();
            continue;
        }
        if (c == '\r' || c == '\n') {
            buf[pos] = '\0';
            neva_putc('\n');
            return pos;
        }
        if ((c == '\b' || c == 127) && pos > 0) {
            pos--;
            neva_print("\b \b");
        } else if (c >= 32 && c < 127) {
            buf[pos++] = c;
            if (mask) neva_putc(mask);
        }
    }
    buf[pos] = '\0';
    return pos;
}
