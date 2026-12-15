#include "generic/uart_console.h"
#include "handle.h"
#include "user_access.h"
#include <stddef.h>
#include <stdint.h>

static void uart_console_ring_push(UartConsole* uc, char c) {
    uc->log_ring[uc->log_total_written % UART_CONSOLE_LOG_RING_SIZE] = c;
    uc->log_total_written++;
}

static void uart_console_putc(IConsole* self, char c) {
    UartConsole* uc = (UartConsole*)self;
    uint64_t flags = spinlock_acquire_irqsave(&uc->tx_lock);
    uart_console_ring_push(uc, c);
    if (!__atomic_load_n(&uc->uart_muted, __ATOMIC_RELAXED)) {
        uc->ops->putc_raw(uc->hw, c);
    }
    spinlock_release(&uc->tx_lock);
    spinlock_irq_restore(flags);
    if (uc->log_event) (void)event_signal(uc->log_event, 1);
}

static void uart_console_print(IConsole* self, const char* str) {
    UartConsole* uc = (UartConsole*)self;
    uint64_t flags = spinlock_acquire_irqsave(&uc->tx_lock);
    int muted = __atomic_load_n(&uc->uart_muted, __ATOMIC_RELAXED) != 0U;
    while (*str) {
        char c = *str++;
        uart_console_ring_push(uc, c);
        if (!muted) uc->ops->putc_raw(uc->hw, c);
    }
    spinlock_release(&uc->tx_lock);
    spinlock_irq_restore(flags);
    if (uc->log_event) (void)event_signal(uc->log_event, 1);
}

static void uart_console_set_uart_mute(IConsole* self, int muted) {
    UartConsole* uc = (UartConsole*)self;
    __atomic_store_n(&uc->uart_muted, muted ? 1U : 0U, __ATOMIC_RELEASE);
}

static char uart_console_getc(IConsole* self) {
    UartConsole* uc = (UartConsole*)self;
    int value = uc->ops->getc_raw(uc->hw);
    return (value < 0) ? 0 : (char)value;
}

static uint64_t uart_console_rpc(NevaObject* self, const NevaMessage* msg) {
    IConsole* console = (IConsole*)self;
    UartConsole* uc = (UartConsole*)self;

    switch (msg->method) {
    case CONSOLE_RPC_PUTC:
        uart_console_putc(console, (char)msg->arg0);
        return 0;
    case CONSOLE_RPC_PRINT: {
        char text[CONSOLE_RPC_TEXT_MAX];
        if (copy_string_from_rpc(msg, text, sizeof(text), (uintptr_t)msg->arg0) < 0) {
            return (uint64_t)-1;
        }
        uart_console_print(console, text);
        return 0;
    }
    case CONSOLE_RPC_GETC:
        return (uint64_t)(uint8_t)uart_console_getc(console);
    case CONSOLE_RPC_GET_SIZE:
        return ((uint64_t)24 << 32) | 80;
    case CONSOLE_RPC_SET_CURSOR:
    case CONSOLE_RPC_GET_CURSOR:
    case CONSOLE_RPC_CLEAR:
    case CONSOLE_RPC_CLEAR_LINE:
    case CONSOLE_RPC_PUT_AT:
    case CONSOLE_RPC_SHOW_CURSOR:
        return 0;
    case CONSOLE_RPC_DUP_READ_EVENT:
        if (!msg->caller || !uc->read_event) return (uint64_t)-1;
        return process_handle_register(
            msg->caller, &uc->read_event->base,
            HANDLE_RIGHT_READ | HANDLE_RIGHT_TRANSFER);
    case CONSOLE_RPC_REGISTER_READ_EVENT: {
        if (!msg->caller || msg->arg1 != 0 || msg->arg2 != 0) {
            return (uint64_t)-1;
        }
        NevaObject* event = process_handle_acquire_typed(
            msg->caller, (neva_handle_t)msg->arg0, HANDLE_RIGHT_WRITE,
            NEVA_OBJECT_EVENT, NULL);
        if (!event) return (uint64_t)-1;
        uint64_t flags = spinlock_acquire_irqsave(&uc->event_lock);
        NevaEvent* previous = uc->registered_read_event;
        uc->registered_read_event = (NevaEvent*)event;
        if (uc->ops->has_rx_data && uc->ops->has_rx_data(uc->hw)) {
            (void)event_signal((NevaEvent*)event, 1);
        }
        spinlock_release(&uc->event_lock);
        spinlock_irq_restore(flags);
        if (previous) object_release(&previous->base);
        return 0;
    }
    case CONSOLE_RPC_READ_OUTPUT: {
        if (!msg->caller) return (uint64_t)-1;
        if (msg->arg0 == 0) {
            uint64_t flags = spinlock_acquire_irqsave(&uc->tx_lock);
            uint64_t total = uc->log_total_written;
            spinlock_release(&uc->tx_lock);
            spinlock_irq_restore(flags);
            return total;
        }
        uint64_t max_len = msg->arg1;
        if (max_len == 0) return 0;
        if (max_len > 512U) max_len = 512U;
        char chunk[512];
        uint64_t flags = spinlock_acquire_irqsave(&uc->tx_lock);
        uint64_t total = uc->log_total_written;
        uint64_t oldest = total > UART_CONSOLE_LOG_RING_SIZE
            ? total - UART_CONSOLE_LOG_RING_SIZE : 0;
        uint64_t offset = msg->arg2;
        if (offset < oldest) offset = oldest;
        uint64_t to_copy = 0;
        if (offset < total) {
            uint64_t available = total - offset;
            to_copy = available < max_len ? available : max_len;
            for (uint64_t i = 0; i < to_copy; i++) {
                chunk[i] = uc->log_ring[(offset + i) % UART_CONSOLE_LOG_RING_SIZE];
            }
        }
        spinlock_release(&uc->tx_lock);
        spinlock_irq_restore(flags);
        if (to_copy > 0
            && copy_to_rpc(msg, (uintptr_t)msg->arg0, chunk, (size_t)to_copy) < 0) {
            return (uint64_t)-1;
        }
        return to_copy;
    }
    case CONSOLE_RPC_DUP_OUTPUT_EVENT:
        if (!msg->caller || !uc->log_event) return (uint64_t)-1;
        return process_handle_register(
            msg->caller, &uc->log_event->base,
            HANDLE_RIGHT_READ | HANDLE_RIGHT_TRANSFER);
    case CONSOLE_RPC_SET_UART_MUTE:
        if (!msg->caller || msg->arg1 != 0 || msg->arg2 != 0) {
            return (uint64_t)-1;
        }
        uart_console_set_uart_mute(console, msg->arg0 != 0);
        return 0;
    default:
        return (uint64_t)-1;
    }
}

static const IConsoleVTable g_uart_console_vtable = {
    .base_vtable = {
        .destroy = NULL,
        .get_type = NULL,
        .rpc = uart_console_rpc,
    },
    .putc = uart_console_putc,
    .print = uart_console_print,
    .getc = uart_console_getc,
    .set_uart_mute = uart_console_set_uart_mute,
};

IConsole* uart_console_init(UartConsole* uc, const UartConsoleOps* ops, void* hw) {
    uc->ops = ops;
    uc->hw = hw;
    object_init_typed(&uc->console.base,
                      (const INevaObjectVTable*)&g_uart_console_vtable,
                      NEVA_OBJECT_CONSOLE);
    spinlock_init(&uc->tx_lock);
    spinlock_init(&uc->event_lock);
    uc->read_event = event_create(0, 1);
    if (uc->read_event) object_acquire(&uc->read_event->base);
    uc->registered_read_event = NULL;
    uc->log_event = event_create(0, 1);
    if (uc->log_event) object_acquire(&uc->log_event->base);
    uc->log_total_written = 0;
    uc->uart_muted = 0;
    return &uc->console;
}

void uart_console_signal_rx(UartConsole* uc) {
    if (!uc) return;
    if (uc->read_event) (void)event_signal(uc->read_event, 1);
    uint64_t flags = spinlock_acquire_irqsave(&uc->event_lock);
    if (uc->registered_read_event) {
        (void)event_signal(uc->registered_read_event, 1);
    }
    spinlock_release(&uc->event_lock);
    spinlock_irq_restore(flags);
}
