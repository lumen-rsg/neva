//
// Multi-Console for Neva OS
//
// Wraps two IConsole* (UART + framebuffer) into one IConsole
// that forwards writes to both. Reads go to framebuffer first, then UART.
//

#include "console.h"
#include "object.h"
#include "user_access.h"
#include <stdint.h>
#include <stddef.h>

typedef struct {
    IConsole   console;
    IConsole*  uart;
    IConsole*  fb;
} MultiConsole;

static MultiConsole g_multi_console;

static void multi_putc(IConsole* self, char c) {
    MultiConsole* mc = (MultiConsole*)self;
    if (mc->uart) {
        const IConsoleVTable* vt = (const IConsoleVTable*)mc->uart->base.vtable;
        vt->putc(mc->uart, c);
    }
    if (mc->fb) {
        const IConsoleVTable* vt = (const IConsoleVTable*)mc->fb->base.vtable;
        vt->putc(mc->fb, c);
    }
}

static void multi_print(IConsole* self, const char* str) {
    MultiConsole* mc = (MultiConsole*)self;
    if (!str) return;
    if (mc->uart) {
        const IConsoleVTable* vt = (const IConsoleVTable*)mc->uart->base.vtable;
        vt->print(mc->uart, str);
    }
    if (mc->fb) {
        const IConsoleVTable* vt = (const IConsoleVTable*)mc->fb->base.vtable;
        vt->print(mc->fb, str);
    }
}

static char multi_getc(IConsole* self) {
    MultiConsole* mc = (MultiConsole*)self;
    // Try framebuffer console first (has keyboard input from virtio-input)
    if (mc->fb) {
        const IConsoleVTable* vt = (const IConsoleVTable*)mc->fb->base.vtable;
        char c = vt->getc(mc->fb);
        if (c) return c;
    }
    // Fall back to UART
    if (mc->uart) {
        const IConsoleVTable* vt = (const IConsoleVTable*)mc->uart->base.vtable;
        return vt->getc(mc->uart);
    }
    return 0;
}

// ============================================================================
// Extended Console Operations — forward to framebuffer only
// ============================================================================

static void multi_set_cursor(IConsole* self, uint32_t row, uint32_t col) {
    MultiConsole* mc = (MultiConsole*)self;
    if (mc->fb) {
        const IConsoleVTable* vt = (const IConsoleVTable*)mc->fb->base.vtable;
        vt->set_cursor(mc->fb, row, col);
    }
}

static uint64_t multi_get_cursor(IConsole* self) {
    MultiConsole* mc = (MultiConsole*)self;
    if (mc->fb) {
        const IConsoleVTable* vt = (const IConsoleVTable*)mc->fb->base.vtable;
        return vt->get_cursor(mc->fb);
    }
    return 0;
}

static uint64_t multi_get_size(IConsole* self) {
    MultiConsole* mc = (MultiConsole*)self;
    if (mc->fb) {
        const IConsoleVTable* vt = (const IConsoleVTable*)mc->fb->base.vtable;
        return vt->get_size(mc->fb);
    }
    // Default for UART-only
    return ((uint64_t)24 << 32) | 80;
}

static void multi_clear(IConsole* self) {
    MultiConsole* mc = (MultiConsole*)self;
    if (mc->fb) {
        const IConsoleVTable* vt = (const IConsoleVTable*)mc->fb->base.vtable;
        vt->clear(mc->fb);
    }
}

static void multi_clear_line(IConsole* self, int mode) {
    MultiConsole* mc = (MultiConsole*)self;
    if (mc->fb) {
        const IConsoleVTable* vt = (const IConsoleVTable*)mc->fb->base.vtable;
        vt->clear_line(mc->fb, mode);
    }
}

static void multi_put_at(IConsole* self, char c, uint32_t row, uint32_t col) {
    MultiConsole* mc = (MultiConsole*)self;
    if (mc->fb) {
        const IConsoleVTable* vt = (const IConsoleVTable*)mc->fb->base.vtable;
        vt->put_at(mc->fb, c, row, col);
    }
}

static void multi_show_cursor(IConsole* self, int visible) {
    MultiConsole* mc = (MultiConsole*)self;
    if (mc->fb) {
        const IConsoleVTable* vt = (const IConsoleVTable*)mc->fb->base.vtable;
        vt->show_cursor(mc->fb, visible);
    }
}

// ============================================================================
// RPC Dispatch
// ============================================================================

static uint64_t multi_rpc(NevaObject* self, const NevaMessage* msg) {
    IConsole* console = (IConsole*)self;

    switch (msg->method) {
    case CONSOLE_RPC_PUTC:        multi_putc(console, (char)msg->arg0); return 0;
    case CONSOLE_RPC_PRINT: {
        char text[CONSOLE_RPC_TEXT_MAX];
        if (copy_string_from_rpc(msg, text, sizeof(text), (uintptr_t)msg->arg0) < 0) {
            return (uint64_t)-1;
        }
        multi_print(console, text);
        return 0;
    }
    case CONSOLE_RPC_GETC:        return (uint64_t)multi_getc(console);
    case CONSOLE_RPC_SET_CURSOR:  multi_set_cursor(console, (uint32_t)msg->arg0, (uint32_t)msg->arg1); return 0;
    case CONSOLE_RPC_GET_CURSOR:  return multi_get_cursor(console);
    case CONSOLE_RPC_GET_SIZE:    return multi_get_size(console);
    case CONSOLE_RPC_CLEAR:       multi_clear(console); return 0;
    case CONSOLE_RPC_CLEAR_LINE:  multi_clear_line(console, (int)msg->arg0); return 0;
    case CONSOLE_RPC_PUT_AT:      multi_put_at(console, (char)msg->arg0,
                                                 (uint32_t)(msg->arg1 >> 16),
                                                 (uint32_t)(msg->arg1 & 0xFFFF)); return 0;
    case CONSOLE_RPC_SHOW_CURSOR: multi_show_cursor(console, (int)msg->arg0); return 0;
    default: return (uint64_t)-1;
    }
}

static const IConsoleVTable multi_console_vtable = {
    .base_vtable = {
        .rpc = multi_rpc,
        .get_type = NULL,
        .destroy = NULL,
    },
    .putc = multi_putc,
    .print = multi_print,
    .getc = multi_getc,
    .set_cursor = multi_set_cursor,
    .get_cursor = multi_get_cursor,
    .get_size = multi_get_size,
    .clear = multi_clear,
    .clear_line = multi_clear_line,
    .put_at = multi_put_at,
    .show_cursor = multi_show_cursor,
};

IConsole* multi_console_init(IConsole* uart, IConsole* fb) {
    g_multi_console.uart = uart;
    g_multi_console.fb = fb;
    object_init_typed(&g_multi_console.console.base,
                      (const INevaObjectVTable*)&multi_console_vtable,
                      NEVA_OBJECT_CONSOLE);
    return &g_multi_console.console;
}
