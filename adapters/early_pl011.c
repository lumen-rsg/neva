#include "early_console.h"
#include <stdint.h>

// QEMU transport for exercising the same diagnostic entry and core.
#define UART_DR (*(volatile uint32_t*)0x09000000UL)
#define UART_FR (*(volatile uint32_t*)0x09000018UL)

void early_console_init(void) {
    // Direct QEMU -kernel boot has no firmware UART initialization.
    *(volatile uint32_t*)0x09000030UL = 0;
    *(volatile uint32_t*)0x09000024UL = 13;
    *(volatile uint32_t*)0x09000028UL = 1;
    *(volatile uint32_t*)0x0900002CUL = (3U << 5) | (1U << 4);
    *(volatile uint32_t*)0x09000030UL = (1U << 9) | (1U << 8) | 1U;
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
