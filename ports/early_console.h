#pragma once
#include <stdint.h>

// Boot-only, polling transport before the allocator and NevaObject runtime exist.
// The board firmware must already have configured the UART clock, baud and pins.
// A successful transmit returns 0; timeout returns -1. RX returns a byte or -1.
void early_console_init(void);
int early_console_putc(char value);
int early_console_getc(void);

// Rebind to an already mapped MMIO view before concurrent console access.
void early_console_set_base(uintptr_t base);
