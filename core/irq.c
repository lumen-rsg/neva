#include "irq.h"
#include "spinlock.h"
#include <stddef.h>

typedef struct {
    uint32_t       intid;
    irq_handler_fn handler;
    void*          ctx;
    int            active;
} IrqEntry;

static IrqEntry irq_table[IRQ_MAX_HANDLERS];
static int irq_count = 0;
static SpinLock irq_table_lock;

#define IRQ_PPI_FIRST 16U
#define IRQ_PPI_LAST  31U
#define IRQ_SHARED_CHAIN_MAX 16U

static int irq_is_ppi(uint32_t intid) {
    return intid >= IRQ_PPI_FIRST && intid <= IRQ_PPI_LAST;
}

void irq_init(void) {
    spinlock_init(&irq_table_lock);
    for (int i = 0; i < IRQ_MAX_HANDLERS; i++) {
        irq_table[i].active = 0;
    }
    irq_count = 0;
}

int irq_register(uint32_t intid, irq_handler_fn handler, void* ctx) {
    if (!handler) return -1;

    uint64_t irq_state = spinlock_acquire_irqsave(&irq_table_lock);

    // A PPI is per-CPU even though its INTID is shared. Secondary CPUs may
    // repeat the primary CPU's registration, but never replace its callback.
    // SPIs support shared handler chains (e.g., PCIe INTx swizzling), while
    // rejecting duplicate (handler, ctx) pairs on the same line.
    uint32_t chain_count = 0;
    for (int i = 0; i < IRQ_MAX_HANDLERS; i++) {
        if (!irq_table[i].active || irq_table[i].intid != intid) continue;

        if (irq_is_ppi(intid)) {
            int result = irq_table[i].handler == handler ? 0 : -1;
            spinlock_release(&irq_table_lock);
            spinlock_irq_restore(irq_state);
            return result;
        }
        if (irq_table[i].handler == handler && irq_table[i].ctx == ctx) {
            spinlock_release(&irq_table_lock);
            spinlock_irq_restore(irq_state);
            return -1;
        }
        chain_count++;
    }

    if (irq_count >= IRQ_MAX_HANDLERS || chain_count >= IRQ_SHARED_CHAIN_MAX) {
        spinlock_release(&irq_table_lock);
        spinlock_irq_restore(irq_state);
        return -1;
    }

    // Find a free slot
    for (int i = 0; i < IRQ_MAX_HANDLERS; i++) {
        if (!irq_table[i].active) {
            irq_table[i].intid = intid;
            irq_table[i].handler = handler;
            irq_table[i].ctx = ctx;
            irq_table[i].active = 1;
            irq_count++;
            spinlock_release(&irq_table_lock);
            spinlock_irq_restore(irq_state);
            return 0;
        }
    }

    spinlock_release(&irq_table_lock);
    spinlock_irq_restore(irq_state);
    return -1;
}

void irq_dispatch(uint32_t intid) {
    irq_handler_fn handlers[IRQ_SHARED_CHAIN_MAX];
    void* ctxs[IRQ_SHARED_CHAIN_MAX];
    uint32_t count = 0;
    uint64_t irq_state = spinlock_acquire_irqsave(&irq_table_lock);

    for (int i = 0; i < IRQ_MAX_HANDLERS && count < IRQ_SHARED_CHAIN_MAX; i++) {
        if (irq_table[i].active && irq_table[i].intid == intid) {
            handlers[count] = irq_table[i].handler;
            ctxs[count] = irq_table[i].ctx;
            count++;
        }
    }

    spinlock_release(&irq_table_lock);
    spinlock_irq_restore(irq_state);

    // Registrations are immutable, so the snapshot stays valid after unlock.
    for (uint32_t i = 0; i < count; i++) {
        if (handlers[i]) handlers[i](intid, ctxs[i]);
    }
}

int irq_has_handler(uint32_t intid) {
    int found = 0;
    uint64_t irq_state = spinlock_acquire_irqsave(&irq_table_lock);

    for (int i = 0; i < IRQ_MAX_HANDLERS; i++) {
        if (irq_table[i].active && irq_table[i].intid == intid) {
            found = 1;
            break;
        }
    }

    spinlock_release(&irq_table_lock);
    spinlock_irq_restore(irq_state);
    return found;
}
