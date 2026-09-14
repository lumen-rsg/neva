#include "kernel_address.h"
#include "console.h"
#include "user_access.h"
#include "spinlock.h"
#include "event.h"
#include "handle.h"
#include "irq.h"
#include "gic.h"
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#define UART0_BASE ((uintptr_t)mmio_to_kernel(0x09000000UL))
#define UART0_DR    ((volatile uint32_t *)(UART0_BASE + 0x00))
#define UART0_FR    ((volatile uint32_t *)(UART0_BASE + 0x18))
#define UART0_IBRD  ((volatile uint32_t *)(UART0_BASE + 0x24))
#define UART0_FBRD  ((volatile uint32_t *)(UART0_BASE + 0x28))
#define UART0_LCR_H ((volatile uint32_t *)(UART0_BASE + 0x2C))
#define UART0_CR    ((volatile uint32_t *)(UART0_BASE + 0x30))
#define UART0_IMSC  ((volatile uint32_t *)(UART0_BASE + 0x38))
#define UART0_MIS   ((volatile uint32_t *)(UART0_BASE + 0x40))
#define UART0_ICR   ((volatile uint32_t *)(UART0_BASE + 0x44))
#define UART0_INTID 33U
#define UART_RX_IRQ ((1U << 4) | (1U << 6))

typedef struct {
    IConsole console;
    SpinLock lock;
    SpinLock event_lock;
    NevaEvent* read_event;
    NevaEvent* registered_read_event;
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
    Pl011Uart* uart = (Pl011Uart*)self;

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
    case CONSOLE_RPC_DUP_READ_EVENT:
        if (!msg->caller || !uart->read_event) return (uint64_t)-1;
        return process_handle_register(
            msg->caller, &uart->read_event->base,
            HANDLE_RIGHT_READ | HANDLE_RIGHT_TRANSFER);
    case CONSOLE_RPC_REGISTER_READ_EVENT: {
        if (!msg->caller || msg->arg1 != 0 || msg->arg2 != 0) {
            return (uint64_t)-1;
        }
        NevaObject* event = process_handle_acquire_typed(
            msg->caller, (neva_handle_t)msg->arg0, HANDLE_RIGHT_WRITE,
            NEVA_OBJECT_EVENT, NULL);
        if (!event) return (uint64_t)-1;
        uint64_t flags = spinlock_acquire_irqsave(&uart->event_lock);
        NevaEvent* previous = uart->registered_read_event;
        uart->registered_read_event = (NevaEvent*)event;
        spinlock_release(&uart->event_lock);
        spinlock_irq_restore(flags);
        if (previous) object_release(&previous->base);
        return 0;
    }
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
    spinlock_init(&global_uart.event_lock);
    global_uart.read_event = event_create(0, 1);
    if (global_uart.read_event) object_acquire(&global_uart.read_event->base);
    return &global_uart.console;
}

static void pl011_rx_irq(uint32_t intid, void* context) {
    Pl011Uart* uart = (Pl011Uart*)context;
    (void)intid;
    uint32_t pending = *UART0_MIS & UART_RX_IRQ;
    if (!pending) return;
    *UART0_ICR = pending;
    if (uart && uart->read_event) (void)event_signal(uart->read_event, 1);
    if (uart) {
        uint64_t flags = spinlock_acquire_irqsave(&uart->event_lock);
        if (uart->registered_read_event) {
            (void)event_signal(uart->registered_read_event, 1);
        }
        spinlock_release(&uart->event_lock);
        spinlock_irq_restore(flags);
    }
}

int pl011_uart_enable_rx_irq(void) {
    if (!global_uart.read_event
        || irq_register(UART0_INTID, pl011_rx_irq, &global_uart) < 0) {
        return -1;
    }
    *UART0_ICR = UART_RX_IRQ;
    *UART0_IMSC |= UART_RX_IRQ;
    gic_enable_spi(UART0_INTID, 0x80);
    return 0;
}
