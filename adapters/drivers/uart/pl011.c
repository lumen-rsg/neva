#include "generic/uart_console.h"
#include "irq.h"
#include "irq_controller.h"
#include "kernel_address.h"
#include <stdint.h>

#define UART0_BASE ((uintptr_t)mmio_to_kernel(0x09000000UL))
#define UART0_DR    ((volatile uint32_t *)(UART0_BASE + 0x00))
#define UART0_FR    ((volatile uint32_t *)(UART0_BASE + 0x18))
#define UART0_IBRD  ((volatile uint32_t *)(UART0_BASE + 0x24))
#define UART0_FBRD  ((volatile uint32_t *)(UART0_BASE + 0x28))
#define UART0_LCR_H ((volatile uint32_t *)(UART0_BASE + 0x2C))
#define UART0_CR    ((volatile uint32_t *)(UART0_BASE + 0x30))
#define UART0_IFLS  ((volatile uint32_t *)(UART0_BASE + 0x34))
#define UART0_IMSC  ((volatile uint32_t *)(UART0_BASE + 0x38))
#define UART0_MIS   ((volatile uint32_t *)(UART0_BASE + 0x40))
#define UART0_ICR   ((volatile uint32_t *)(UART0_BASE + 0x44))
#define UART0_INTID 33U
#define UART_RX_IRQ ((1U << 4) | (1U << 6))
#define PL011_RX_RING_SIZE 1024U
#define PL011_RX_RING_MASK (PL011_RX_RING_SIZE - 1U)

static UartConsole g_pl011;
_Alignas(64) static SpinLock g_pl011_rx_lock;
static uint8_t g_pl011_rx_ring[PL011_RX_RING_SIZE];
static uint32_t g_pl011_rx_head;
static uint32_t g_pl011_rx_tail;

static void pl011_putc_raw(void* hw, char c) {
    (void)hw;
    while (*UART0_FR & (1U << 5)) {}
    *UART0_DR = (uint8_t)c;
}

static void pl011_drain_hw_rx_locked(void) {
    while ((*UART0_FR & (1U << 4)) == 0U) {
        uint8_t ch = (uint8_t)(*UART0_DR & 0xFFU);
        uint32_t next = (g_pl011_rx_head + 1U) & PL011_RX_RING_MASK;
        if (next != g_pl011_rx_tail) {
            g_pl011_rx_ring[g_pl011_rx_head] = ch;
            g_pl011_rx_head = next;
        }
    }
}

static int pl011_getc_raw(void* hw) {
    (void)hw;
    uint64_t flags = spinlock_acquire_irqsave(&g_pl011_rx_lock);
    pl011_drain_hw_rx_locked();
    int value = -1;
    if (g_pl011_rx_tail != g_pl011_rx_head) {
        value = (int)g_pl011_rx_ring[g_pl011_rx_tail];
        g_pl011_rx_tail = (g_pl011_rx_tail + 1U) & PL011_RX_RING_MASK;
    }
    spinlock_release(&g_pl011_rx_lock);
    spinlock_irq_restore(flags);
    return value;
}

static int pl011_has_rx_data(void* hw) {
    (void)hw;
    uint64_t flags = spinlock_acquire_irqsave(&g_pl011_rx_lock);
    pl011_drain_hw_rx_locked();
    int has = (g_pl011_rx_tail != g_pl011_rx_head) ? 1 : 0;
    spinlock_release(&g_pl011_rx_lock);
    spinlock_irq_restore(flags);
    return has;
}

static const UartConsoleOps g_pl011_ops = {
    .putc_raw = pl011_putc_raw,
    .getc_raw = pl011_getc_raw,
    .has_rx_data = pl011_has_rx_data,
};

IConsole* pl011_uart_init(void) {
    spinlock_init(&g_pl011_rx_lock);
    g_pl011_rx_head = 0U;
    g_pl011_rx_tail = 0U;

    // 1. Disable UART
    *UART0_CR = 0;

    // 2. Set Baud Rate (24MHz clock, 115200 baud)
    *UART0_IBRD = 13;
    *UART0_FBRD = 1;

    // 3. Enable FIFOs (bit 4), 8-bit word length (bits 5, 6), lowest RX trigger
    *UART0_LCR_H = (1U << 4) | (1U << 5) | (1U << 6);
    *UART0_IFLS = 0;

    // 4. Enable UART (bit 0), Transmit (bit 8), Receive (bit 9)
    *UART0_CR = (1U << 0) | (1U << 8) | (1U << 9);

    return uart_console_init(&g_pl011, &g_pl011_ops, NULL);
}

static void pl011_rx_irq(uint32_t intid, void* context) {
    (void)intid;
    UartConsole* uc = (UartConsole*)context;
    uint32_t pending = *UART0_MIS & UART_RX_IRQ;
    if (!pending) return;
    uint64_t flags = spinlock_acquire_irqsave(&g_pl011_rx_lock);
    pl011_drain_hw_rx_locked();
    spinlock_release(&g_pl011_rx_lock);
    spinlock_irq_restore(flags);
    *UART0_ICR = pending;
    uart_console_signal_rx(uc);
}

int pl011_uart_enable_rx_irq(void) {
    if (!g_pl011.read_event
        || irq_register(UART0_INTID, pl011_rx_irq, &g_pl011) < 0) {
        return -1;
    }
    *UART0_ICR = UART_RX_IRQ;
    *UART0_IMSC |= UART_RX_IRQ;
    irq_controller_enable_line(UART0_INTID, 0x80, 0);
    return 0;
}
