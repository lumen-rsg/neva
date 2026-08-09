#include "console.h"
#include "user_access.h"
#include "spinlock.h"
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#define UART0_BASE  0x09000000
#define UART0_DR    ((volatile uint32_t *)(UART0_BASE + 0x00))
#define UART0_FR    ((volatile uint32_t *)(UART0_BASE + 0x18))
#define UART0_IBRD  ((volatile uint32_t *)(UART0_BASE + 0x24))
#define UART0_FBRD  ((volatile uint32_t *)(UART0_BASE + 0x28))
#define UART0_LCR_H ((volatile uint32_t *)(UART0_BASE + 0x2C))
#define UART0_CR    ((volatile uint32_t *)(UART0_BASE + 0x30))

typedef struct {
    IConsole console;
    SpinLock lock;
} Pl011Uart;

static void pl011_putc_raw(char c) {
    // Wait until Transmit Holding Register is empty
    while (*UART0_FR & (1 << 5));
    *UART0_DR = c;
}

static void pl011_putc(IConsole* self, char c) {
    Pl011Uart* uart = (Pl011Uart*)self;
    uint64_t flags = spinlock_acquire_irqsave(&uart->lock);
    pl011_putc_raw(c);
    spinlock_release(&uart->lock);
    spinlock_irq_restore(flags);
}

static void pl011_print(IConsole* self, const char* str) {
    Pl011Uart* uart = (Pl011Uart*)self;
    uint64_t flags = spinlock_acquire_irqsave(&uart->lock);
    while (*str) pl011_putc_raw(*str++);
    spinlock_release(&uart->lock);
    spinlock_irq_restore(flags);
}

static char pl011_getc(IConsole* self) {
    (void)self;
    // If the Receive FIFO Empty bit is set, return 0 immediately.
    if (*UART0_FR & (1 << 4)) {
        return 0;
    }
    return (char)(*UART0_DR & 0xFF);
}

static uint64_t pl011_rpc(NevaObject* self, const NevaMessage* msg) {
    IConsole* console = (IConsole*)self;

    switch (msg->method) {
    case CONSOLE_RPC_PUTC:        pl011_putc(console, (char)msg->arg0); return 0;
    case CONSOLE_RPC_PRINT: {
        char text[CONSOLE_RPC_TEXT_MAX];
        if (copy_string_from_rpc(msg, text, sizeof(text), (uintptr_t)msg->arg0) < 0) {
            return (uint64_t)-1;
        }
        pl011_print(console, text);
        return 0;
    }
    case CONSOLE_RPC_GETC:        return (uint64_t)pl011_getc(console);
    case CONSOLE_RPC_SET_CURSOR:  return 0;  // no-op on UART
    case CONSOLE_RPC_GET_CURSOR:  return 0;
    case CONSOLE_RPC_GET_SIZE:    return ((uint64_t)24 << 32) | 80;
    case CONSOLE_RPC_CLEAR:       return 0;
    case CONSOLE_RPC_CLEAR_LINE:  return 0;
    case CONSOLE_RPC_PUT_AT:      return 0;
    case CONSOLE_RPC_SHOW_CURSOR: return 0;
    default: return (uint64_t)-1;
    }
}

// Fixed VTable (matching the corrected object.h)
static const IConsoleVTable pl011_vtable = {
    .base_vtable = {
        .destroy = NULL,
        .get_type = NULL,
        .rpc = pl011_rpc
    },
    .putc = pl011_putc,
    .print = pl011_print,
    .getc = pl011_getc // NEW!
};

static Pl011Uart global_uart;

IConsole* pl011_uart_init(void) {
    // 1. Disable UART
    *UART0_CR = 0;

    // 2. Set Baud Rate (For QEMU this doesn't matter much, but for HW it does)
    // Assuming 24MHz clock, 115200 baud
    *UART0_IBRD = 13;
    *UART0_FBRD = 1;

    // 3. Enable FIFOs (bit 4), 8-bit word length (bits 5, 6)
    *UART0_LCR_H = (1 << 4) | (1 << 5) | (1 << 6);

    // 4. Enable UART (bit 0), Transmit (bit 8), Receive (bit 9)
    *UART0_CR = (1 << 0) | (1 << 8) | (1 << 9);

    object_init_typed(&global_uart.console.base,
                      (const INevaObjectVTable*)&pl011_vtable,
                      NEVA_OBJECT_CONSOLE);
    spinlock_init(&global_uart.lock);
    return &global_uart.console;
}
