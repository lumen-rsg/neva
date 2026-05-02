#include "irq.h"

typedef struct {
    uint32_t       intid;
    irq_handler_fn handler;
    void*          ctx;
    int            active;
} IrqEntry;

static IrqEntry irq_table[IRQ_MAX_HANDLERS];
static int irq_count = 0;

void irq_init(void) {
    for (int i = 0; i < IRQ_MAX_HANDLERS; i++) {
        irq_table[i].active = 0;
    }
    irq_count = 0;
}

int irq_register(uint32_t intid, irq_handler_fn handler, void* ctx) {
    if (!handler) return -1;
    if (irq_count >= IRQ_MAX_HANDLERS) return -1;

    // Find a free slot
    for (int i = 0; i < IRQ_MAX_HANDLERS; i++) {
        if (!irq_table[i].active) {
            irq_table[i].intid = intid;
            irq_table[i].handler = handler;
            irq_table[i].ctx = ctx;
            irq_table[i].active = 1;
            irq_count++;
            return 0;
        }
    }
    return -1;
}

void irq_dispatch(uint32_t intid) {
    for (int i = 0; i < IRQ_MAX_HANDLERS; i++) {
        if (irq_table[i].active && irq_table[i].intid == intid) {
            irq_table[i].handler(intid, irq_table[i].ctx);
            return;
        }
    }
}

int irq_has_handler(uint32_t intid) {
    for (int i = 0; i < IRQ_MAX_HANDLERS; i++) {
        if (irq_table[i].active && irq_table[i].intid == intid) {
            return 1;
        }
    }
    return 0;
}
