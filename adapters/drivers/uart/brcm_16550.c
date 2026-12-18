#include "arch_cpu.h"
#include "early_console.h"
#include "generic/uart_console.h"
#include "kernel_address.h"
#include "kernel_platform.h"

extern void mips32_dump_diag(void);

#define RX_CAPACITY 1024U

typedef struct {
    UartConsole uc;
    SpinLock rx_lock;
    uint8_t rx[RX_CAPACITY];
    uint32_t head;
    uint32_t tail;
    int poll_active;
} BrcmUart;

static BrcmUart g_uart;

static void brcm_putc_raw(void* hw, char value) {
    (void)hw;
    if (value == '\n') (void)early_console_putc('\r');
    (void)early_console_putc(value);
}

static int brcm_getc_raw(void* hw) {
    BrcmUart* uart = (BrcmUart*)hw;
    uint64_t flags = spinlock_acquire_irqsave(&uart->rx_lock);
    int value = -1;
    if (uart->head != uart->tail) {
        value = uart->rx[uart->tail++ % RX_CAPACITY];
    } else {
        value = early_console_getc();
    }
    spinlock_release(&uart->rx_lock);
    spinlock_irq_restore(flags);
    return value;
}

static int brcm_has_rx_data(void* hw) {
    BrcmUart* uart = (BrcmUart*)hw;
    uint64_t flags = spinlock_acquire_irqsave(&uart->rx_lock);
    int has_data = (uart->head != uart->tail);
    spinlock_release(&uart->rx_lock);
    spinlock_irq_restore(flags);
    return has_data;
}

static const UartConsoleOps g_brcm_ops = {
    .putc_raw = brcm_putc_raw,
    .getc_raw = brcm_getc_raw,
    .has_rx_data = brcm_has_rx_data,
};

IConsole* brcm_16550_uart_init(void) {
    early_console_set_base((uintptr_t)mmio_to_kernel(kernel_platform()->uart));
    early_console_init();
    spinlock_init(&g_uart.rx_lock);
    g_uart.head = 0;
    g_uart.tail = 0;
    g_uart.poll_active = 0;
    return uart_console_init(&g_uart.uc, &g_brcm_ops, &g_uart);
}

void brcm_16550_poll_rx(void) {
    if (!g_uart.poll_active) return;
    int diag = 0;
    uint64_t flags = spinlock_acquire_irqsave(&g_uart.rx_lock);
    for (unsigned i = 0; i < 64U; i++) {
        int value = early_console_getc();
        if (value < 0) break;
        if (value == 0x14) {
            diag = 1;
            continue;
        }
        if (g_uart.head - g_uart.tail < RX_CAPACITY) {
            g_uart.rx[g_uart.head++ % RX_CAPACITY] = (uint8_t)value;
        }
    }
    int has_data = (g_uart.head != g_uart.tail);
    spinlock_release(&g_uart.rx_lock);
    spinlock_irq_restore(flags);
    if (diag) mips32_dump_diag();
    if (has_data) uart_console_signal_rx(&g_uart.uc);
}

int brcm_16550_uart_enable_rx_irq(void) {
    g_uart.poll_active = 1;
    return 0;
}
