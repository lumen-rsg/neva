#pragma once
#include <stdint.h>

// Maximum number of registered IRQ handlers
#define IRQ_MAX_HANDLERS 32

// IRQ handler callback: receives the INTID and driver-provided context.
typedef void (*irq_handler_fn)(uint32_t intid, void* ctx);

// Initialize the IRQ dispatch table (call once at boot).
void irq_init(void);

// Register a handler for a specific interrupt ID.
// PPIs (INTIDs 16-31) may be registered repeatedly with the same handler so
// each CPU can perform its local setup. The first context remains authoritative.
// Conflicting PPI handlers and every duplicate SPI registration fail closed.
// Returns 0 on success, -1 on invalid or conflicting registration/table full.
int irq_register(uint32_t intid, irq_handler_fn handler, void* ctx);

// Dispatch an interrupt to its registered handler (if any).
// Called from handle_irq in trap.c after gic_acknowledge().
void irq_dispatch(uint32_t intid);

// Returns non-zero when an immutable handler registration exists.
int irq_has_handler(uint32_t intid);

// IRQ masking helpers (DAIF register)
// DAIFSet/DAIFClr immediate: bit0=D, bit1=A, bit2=I(IRQ), bit3=F
static inline void irq_disable(void) {
    __asm__ volatile("msr daifset, #4" ::: "memory");  // Set I bit (mask IRQ)
}

static inline void irq_enable(void) {
    __asm__ volatile("msr daifclr, #4" ::: "memory");  // Clear I bit (unmask IRQ)
}
