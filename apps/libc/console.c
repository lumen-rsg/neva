//
// apps/libc/console.c — Console and line-input wrappers
//

#include "libc_internal.h"
#include "console_limits.h"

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

static const char* neva_log_tag(int level) {
    if (level == NEVA_LOG_ERR) return "[\033[1;31m ERR! \033[0m]  ::  ";
    if (level == NEVA_LOG_WARN) return "[\033[1;33m WARN \033[0m]  ::  ";
    if (level == NEVA_LOG_INFO) return "[\033[1;36m INFO \033[0m]  ::  ";
    return "[\033[1;32m  OK  \033[0m]  ::  ";
}

static size_t neva_log_append_str(char* buf, size_t cap, size_t pos,
                                  const char* s) {
    if (!s) return pos;
    for (size_t i = 0; s[i] && pos + 2U < cap; i++) {
        buf[pos++] = s[i];
    }
    return pos;
}

static size_t neva_log_append_u64(char* buf, size_t cap, size_t pos,
                                  uint64_t val) {
    char tmp[24];
    size_t tpos = 0;
    if (val == 0) {
        tmp[tpos++] = '0';
    } else {
        while (val > 0 && tpos < sizeof(tmp)) {
            tmp[tpos++] = (char)('0' + (val % 10U));
            val /= 10U;
        }
    }
    while (tpos > 0 && pos + 2U < cap) {
        buf[pos++] = tmp[--tpos];
    }
    return pos;
}

void neva_println(const char* s) {
    if (!s) s = "";
    size_t len = strlen(s);
    char buf[CONSOLE_RPC_TEXT_MAX];
    if (len < sizeof(buf) - 1U) {
        memcpy(buf, s, len);
        buf[len] = '\n';
        buf[len + 1U] = '\0';
        neva_print(buf);
        return;
    }
    neva_print(s);
    neva_putc('\n');
}

void neva_log_emit(int level, const char* msg) {
    char buf[384];
    size_t pos = 0;
    pos = neva_log_append_str(buf, sizeof(buf), pos, neva_log_tag(level));
    pos = neva_log_append_str(buf, sizeof(buf), pos, msg);
    buf[pos++] = '\n';
    buf[pos] = '\0';
    neva_print(buf);
}

void neva_log_kv(int level, const char* key, const char* val) {
    char buf[384];
    size_t pos = 0;
    pos = neva_log_append_str(buf, sizeof(buf), pos, neva_log_tag(level));
    pos = neva_log_append_str(buf, sizeof(buf), pos, key);
    pos = neva_log_append_str(buf, sizeof(buf), pos, val);
    buf[pos++] = '\n';
    buf[pos] = '\0';
    neva_print(buf);
}

void neva_log_u64(int level, const char* prefix, uint64_t val) {
    char buf[384];
    size_t pos = 0;
    pos = neva_log_append_str(buf, sizeof(buf), pos, neva_log_tag(level));
    pos = neva_log_append_str(buf, sizeof(buf), pos, prefix);
    pos = neva_log_append_u64(buf, sizeof(buf), pos, val);
    buf[pos++] = '\n';
    buf[pos] = '\0';
    neva_print(buf);
}

void neva_log_ok(const char* msg) {
    neva_log_emit(NEVA_LOG_OK, msg);
}

void neva_log_warn(const char* msg) {
    neva_log_emit(NEVA_LOG_WARN, msg);
}

void neva_log_err(const char* msg) {
    neva_log_emit(NEVA_LOG_ERR, msg);
}

void neva_log_info(const char* msg) {
    neva_log_emit(NEVA_LOG_INFO, msg);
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
