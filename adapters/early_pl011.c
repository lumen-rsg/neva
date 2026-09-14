#include "early_console.h"
#include <stdint.h>

static uintptr_t g_uart_base = 0x09000000UL;

void early_console_set_base(uintptr_t base) { g_uart_base = base; }

// QEMU transport for exercising the same diagnostic entry and core.
#define UART_DR (*(volatile uint32_t*)(g_uart_base + 0x00UL))
#define UART_FR (*(volatile uint32_t*)(g_uart_base + 0x18UL))

void early_console_init(void) {
    // Direct QEMU -kernel boot has no firmware UART initialization.
    *(volatile uint32_t*)(g_uart_base + 0x30UL) = 0;
    *(volatile uint32_t*)(g_uart_base + 0x24UL) = 13;
    *(volatile uint32_t*)(g_uart_base + 0x28UL) = 1;
    *(volatile uint32_t*)(g_uart_base + 0x2CUL) = (3U << 5) | (1U << 4);
    *(volatile uint32_t*)(g_uart_base + 0x30UL) = (1U << 9) | (1U << 8) | 1U;
}

int early_console_putc(char value) {
    for (unsigned int i = 0; i < 1000000U; i++) {
        if (!(UART_FR & (1U << 5))) {
            UART_DR = (uint8_t)value;
            return 0;
        }
    }
    return -1;
}

int early_console_getc(void) {
    return (UART_FR & (1U << 4)) ? -1 : (int)(UART_DR & 0xFFU);
}
