#include "early_console.h"
#include <stdint.h>

// RK3588 UART2, Orange Pi 5 Ultra debug header: 32-bit accesses, reg-shift=2.
// Inherit U-Boot's 1500000n8 and UART2 M0 pinmux; do not reprogram the CRU/GRF.
static uintptr_t g_uart_base = 0xFEB50000UL;
void early_console_set_base(uintptr_t base) { g_uart_base = base; }
#define UART_RBR_THR (*(volatile uint32_t*)(g_uart_base + 0x00))
#define UART_LSR (*(volatile uint32_t*)(g_uart_base + 0x14))
#define UART_TX_EMPTY (1U << 5)
#define UART_RX_READY (1U << 0)

void early_console_init(void) {
    // U-Boot owns the clock, pinmux and baud-rate setup for this milestone.
}

static inline void early_io_barrier(void) {
#if defined(__aarch64__)
    __asm__ volatile("dsb sy" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

int early_console_putc(char value) {
    for (unsigned int i = 0; i < 1000000U; i++) {
        if (UART_LSR & UART_TX_EMPTY) {
            UART_RBR_THR = (uint8_t)value;
            early_io_barrier();
            return 0;
        }
    }
    return -1;
}

int early_console_getc(void) {
    if (!(UART_LSR & UART_RX_READY)) return -1;
    return (int)(UART_RBR_THR & 0xFFU);
}
