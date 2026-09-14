#include "kernel_platform.h"
#include "kernel_address.h"
#include "early_console.h"
#include "user_access.h"
#include "spinlock.h"
#include "event.h"
#include "handle.h"
#include "irq.h"
#include "gic.h"

// UART2: Linux rk3588-base.dtsi specifies SPI 333, 32-bit registers, shift 2.
// Firmware retains ownership of baud, clocks and pinmux for UART bring-up.
#define UART_INTID (32U + 333U)
#define RX_CAPACITY 1024U
#define UART_REG(offset) (*(volatile uint32_t*)((uintptr_t)mmio_to_kernel( \
    kernel_platform()->uart) + (offset)))

typedef struct {
    IConsole console;
    SpinLock tx_lock;
    SpinLock rx_lock;
    NevaEvent* read_event;
    NevaEvent* registered_event;
    uint8_t rx[RX_CAPACITY];
    uint32_t head;
    uint32_t tail;
    int interrupts;
} DwUart;
static DwUart g_uart;

static void dw_raw(char value) {
    if (value == '\n') (void)early_console_putc('\r');
    (void)early_console_putc(value);
}
static void dw_putc(IConsole* console, char value) {
    DwUart* uart = (DwUart*)console;
    uint64_t flags = spinlock_acquire_irqsave(&uart->tx_lock);
    dw_raw(value);
    spinlock_release(&uart->tx_lock);
    spinlock_irq_restore(flags);
}
static void dw_print(IConsole* console, const char* text) {
    DwUart* uart = (DwUart*)console;
    uint64_t flags = spinlock_acquire_irqsave(&uart->tx_lock);
    while (*text) dw_raw(*text++);
    spinlock_release(&uart->tx_lock);
    spinlock_irq_restore(flags);
}
static char dw_getc(IConsole* console) {
    DwUart* uart = (DwUart*)console;
    uint64_t flags = spinlock_acquire_irqsave(&uart->rx_lock);
    int value = 0;
    if (uart->head != uart->tail) value = uart->rx[uart->tail++ % RX_CAPACITY];
    else if (!uart->interrupts) {
        value = early_console_getc();
        if (value < 0) value = 0;
    }
    spinlock_release(&uart->rx_lock);
    spinlock_irq_restore(flags);
    return (char)value;
}
static uint64_t dw_rpc(NevaObject* self, const NevaMessage* message) {
    IConsole* console = (IConsole*)self;
    DwUart* uart = (DwUart*)self;
    switch (message->method) {
    case CONSOLE_RPC_PUTC: dw_putc(console, (char)message->arg0); return 0;
    case CONSOLE_RPC_PRINT: {
        char text[CONSOLE_RPC_TEXT_MAX];
        if (copy_string_from_rpc(message, text, sizeof(text), (uintptr_t)message->arg0) < 0)
            return (uint64_t)-1;
        dw_print(console, text);
        return 0;
    }
    case CONSOLE_RPC_GETC: return (uint8_t)dw_getc(console);
    case CONSOLE_RPC_GET_SIZE: return ((uint64_t)24 << 32) | 80;
    case CONSOLE_RPC_SET_CURSOR:
    case CONSOLE_RPC_GET_CURSOR:
    case CONSOLE_RPC_CLEAR:
    case CONSOLE_RPC_CLEAR_LINE:
    case CONSOLE_RPC_PUT_AT:
    case CONSOLE_RPC_SHOW_CURSOR: return 0;
    case CONSOLE_RPC_DUP_READ_EVENT:
        if (!message->caller || !uart->read_event) return (uint64_t)-1;
        return process_handle_register(message->caller, &uart->read_event->base,
                                       HANDLE_RIGHT_READ | HANDLE_RIGHT_TRANSFER);
    case CONSOLE_RPC_REGISTER_READ_EVENT: {
        if (!message->caller || message->arg1 || message->arg2) return (uint64_t)-1;
        NevaObject* event = process_handle_acquire_typed(message->caller,
            (neva_handle_t)message->arg0, HANDLE_RIGHT_WRITE, NEVA_OBJECT_EVENT, NULL);
        if (!event) return (uint64_t)-1;
        uint64_t flags = spinlock_acquire_irqsave(&uart->rx_lock);
        NevaEvent* previous = uart->registered_event;
        uart->registered_event = (NevaEvent*)event;
        if (uart->head != uart->tail) (void)event_signal((NevaEvent*)event, 1);
        spinlock_release(&uart->rx_lock);
        spinlock_irq_restore(flags);
        if (previous) object_release(&previous->base);
        return 0;
    }
    default: return (uint64_t)-1;
    }
}
static const IConsoleVTable g_vtable = {
    .base_vtable = { .rpc = dw_rpc },
    .putc = dw_putc, .print = dw_print, .getc = dw_getc,
};
IConsole* dw_apb_uart_init(void) {
    early_console_set_base((uintptr_t)mmio_to_kernel(kernel_platform()->uart));
    early_console_init();
    UART_REG(0x04) = 0; // Mask inherited interrupts until GIC and event are ready.
    object_init_typed(&g_uart.console.base, &g_vtable.base_vtable, NEVA_OBJECT_CONSOLE);
    spinlock_init(&g_uart.tx_lock);
    spinlock_init(&g_uart.rx_lock);
    g_uart.read_event = event_create(0, 1);
    if (g_uart.read_event) object_acquire(&g_uart.read_event->base);
    return &g_uart.console;
}
static void dw_rx_irq(uint32_t intid, void* context) {
    (void)intid;
    DwUart* uart = context;
    uint64_t flags = spinlock_acquire_irqsave(&uart->rx_lock);
    // Drain the FIFO even when the software ring fills, preventing an IRQ storm.
    for (unsigned i = 0; i < RX_CAPACITY; i++) {
        int value = early_console_getc();
        if (value < 0) break;
        if (uart->head - uart->tail < RX_CAPACITY)
            uart->rx[uart->head++ % RX_CAPACITY] = (uint8_t)value;
    }
    if (uart->head != uart->tail) {
        if (uart->read_event) (void)event_signal(uart->read_event, 1);
        if (uart->registered_event) (void)event_signal(uart->registered_event, 1);
    }
    spinlock_release(&uart->rx_lock);
    spinlock_irq_restore(flags);
}
int dw_apb_uart_enable_rx_irq(void) {
    if (!g_uart.read_event || irq_register(UART_INTID, dw_rx_irq, &g_uart) < 0) return -1;
    g_uart.interrupts = 1;
    gic_enable_spi_level(UART_INTID, 0x80);
    UART_REG(0x04) = 1; // Received-data and character-timeout interrupts, TX remains polled.
    __asm__ volatile("dsb sy" ::: "memory");
    return 0;
}
