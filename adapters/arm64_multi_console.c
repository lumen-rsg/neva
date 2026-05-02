//
// Multi-Console for Neva OS
//
// Wraps two IConsole* (UART + framebuffer) into one IConsole
// that forwards writes to both. Reads go to UART only.
//

#include "console.h"
#include "object.h"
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
    if (!str) return;
    while (*str) multi_putc(self, *str++);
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

// RPC dispatch — same method numbers as pl011_rpc:
//   method 1 = putc(arg0), method 2 = print(arg0), method 3 = getc()
static uint64_t multi_rpc(NevaObject* self, const NevaMessage* msg) {
    IConsole* console = (IConsole*)self;

    switch (msg->method) {
    case 1: multi_putc(console, (char)msg->arg0); return 0;
    case 2: multi_print(console, (const char*)msg->arg0); return 0;
    case 3: return (uint64_t)multi_getc(console);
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
};

IConsole* multi_console_init(IConsole* uart, IConsole* fb) {
    g_multi_console.uart = uart;
    g_multi_console.fb = fb;
    object_init(&g_multi_console.console.base,
                (const INevaObjectVTable*)&multi_console_vtable);
    return &g_multi_console.console;
}
