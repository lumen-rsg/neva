#pragma once

#include "console.h"
#include "event.h"
#include "spinlock.h"

#define UART_CONSOLE_LOG_RING_SIZE 65536U

typedef struct {
    void (*putc_raw)(void* hw, char c);
    int (*getc_raw)(void* hw);
    int (*has_rx_data)(void* hw);
} UartConsoleOps;

typedef struct {
    IConsole console;
    const UartConsoleOps* ops;
    void* hw;
    SpinLock tx_lock;
    SpinLock event_lock;
    NevaEvent* read_event;
    NevaEvent* registered_read_event;
    NevaEvent* log_event;
    char log_ring[UART_CONSOLE_LOG_RING_SIZE];
    uint64_t log_total_written;
    uint32_t uart_muted;
} UartConsole;

IConsole* uart_console_init(UartConsole* uc, const UartConsoleOps* ops, void* hw);
void uart_console_signal_rx(UartConsole* uc);
