#include "arch_cpu.h"
#include "early_console.h"
#include "generic/uart_console.h"
#include "irq.h"
#include "irq_controller.h"
#include "kernel_address.h"
#include "kernel_platform.h"

// UART2: Linux rk3588-base.dtsi specifies SPI 333, 32-bit registers, shift 2.
// Firmware retains ownership of baud, clocks and pinmux for UART bring-up.
#define UART_INTID (32U + 333U)
#define RX_CAPACITY 1024U
#define UART_REG(offset) (*(volatile uint32_t*)((uintptr_t)mmio_to_kernel( \
    kernel_platform()->uart) + (offset)))

typedef struct {
    UartConsole uc;
    SpinLock rx_lock;
    uint8_t rx[RX_CAPACITY];
    uint32_t head;
    uint32_t tail;
    int interrupts;
} DwUart;

static DwUart g_uart;

static void dw_putc_raw(void* hw, char value) {
    (void)hw;
    if (value == '\n') (void)early_console_putc('\r');
    (void)early_console_putc(value);
}

static int dw_getc_raw(void* hw) {
    DwUart* uart = (DwUart*)hw;
    uint64_t flags = spinlock_acquire_irqsave(&uart->rx_lock);
    int value = -1;
    if (uart->head != uart->tail) {
        value = uart->rx[uart->tail++ % RX_CAPACITY];
    } else if (!uart->interrupts) {
        value = early_console_getc();
    }
    spinlock_release(&uart->rx_lock);
    spinlock_irq_restore(flags);
    return value;
}

static int dw_has_rx_data(void* hw) {
    DwUart* uart = (DwUart*)hw;
    uint64_t flags = spinlock_acquire_irqsave(&uart->rx_lock);
    int has_data = (uart->head != uart->tail);
    spinlock_release(&uart->rx_lock);
    spinlock_irq_restore(flags);
    return has_data;
}

static const UartConsoleOps g_dw_ops = {
    .putc_raw = dw_putc_raw,
    .getc_raw = dw_getc_raw,
    .has_rx_data = dw_has_rx_data,
};

IConsole* dw_apb_uart_init(void) {
    early_console_set_base((uintptr_t)mmio_to_kernel(kernel_platform()->uart));
    early_console_init();
    UART_REG(0x04) = 0; // Mask inherited interrupts until GIC and event are ready.
    spinlock_init(&g_uart.rx_lock);
    g_uart.head = 0;
    g_uart.tail = 0;
    g_uart.interrupts = 0;
    return uart_console_init(&g_uart.uc, &g_dw_ops, &g_uart);
}

static void dw_rx_irq(uint32_t intid, void* context) {
    (void)intid;
    DwUart* uart = (DwUart*)context;
    uint64_t flags = spinlock_acquire_irqsave(&uart->rx_lock);
    // Drain the FIFO even when the software ring fills, preventing an IRQ storm.
    for (unsigned i = 0; i < RX_CAPACITY; i++) {
        int value = early_console_getc();
        if (value < 0) break;
        if (uart->head - uart->tail < RX_CAPACITY)
            uart->rx[uart->head++ % RX_CAPACITY] = (uint8_t)value;
    }
    int has_data = (uart->head != uart->tail);
    spinlock_release(&uart->rx_lock);
    spinlock_irq_restore(flags);
    if (has_data) uart_console_signal_rx(&uart->uc);
}

int dw_apb_uart_enable_rx_irq(void) {
    if (!g_uart.uc.read_event || irq_register(UART_INTID, dw_rx_irq, &g_uart) < 0) return -1;
    g_uart.interrupts = 1;
    irq_controller_enable_line(UART_INTID, 0x80, 1);
    UART_REG(0x04) = 1; // Received-data and character-timeout interrupts, TX remains polled.
    arch_memory_barrier_system();
    return 0;
}
