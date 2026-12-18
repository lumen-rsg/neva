#include "early_console.h"
#include <stdint.h>

// Broadcom BCM7231 UARTA (16550A-compatible, 32-bit registers at stride 4) in KSEG1.
// Inherits Cassiopeia's 115200 8N1 setup; does not reprogram clocks or pinmux.
static uintptr_t g_uart_base = 0xB0406980UL;

void early_console_set_base(uintptr_t base) {
    g_uart_base = base;
}

#define UART_RBR_THR (*(volatile uint32_t*)(g_uart_base + 0x00U))
#define UART_LSR     (*(volatile uint32_t*)(g_uart_base + 0x14U))
#define UART_TX_EMPTY (1U << 5)
#define UART_RX_READY (1U << 0)

void early_console_init(void) {
}

static inline void early_io_barrier(void) {
#if defined(__mips__)
    __asm__ volatile("sync" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

int early_console_putc(char value) {
    for (unsigned int i = 0; i < 1000000U; i++) {
        if ((UART_LSR & UART_TX_EMPTY) != 0U) {
            UART_RBR_THR = (uint8_t)value;
            early_io_barrier();
            return 0;
        }
    }
    return -1;
}

int early_console_getc(void) {
    if ((UART_LSR & UART_RX_READY) == 0U) {
        return -1;
    }
    return (int)(UART_RBR_THR & 0xFFU);
}
