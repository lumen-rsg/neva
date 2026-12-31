#include "irq.h"
#include "spinlock.h"
#include <stddef.h>

#define IRQ_DIRECT_MAX 1024U
#define IRQ_PPI_FIRST 16U
#define IRQ_PPI_LAST  31U
#define IRQ_SHARED_CHAIN_MAX 16U

typedef struct {
    irq_handler_fn handler;
    void*          ctx;
    uint32_t       intid;
    int32_t        next; // Next slot index in shared SPI chain, or -1.
} IrqSlot;

// Direct-indexed head table: 0 = unregistered, otherwise (head_slot + 1).
// Registrations are immutable once published, allowing lock-free acquire reads
// on hard-IRQ dispatch and eliminating global lock contention across CPUs.
static _Alignas(64) uint8_t g_irq_head[IRQ_DIRECT_MAX];
static _Alignas(64) IrqSlot g_irq_slots[IRQ_MAX_HANDLERS];
static struct {
    _Alignas(64) SpinLock lock;
    uint8_t pad[64 - sizeof(SpinLock)];
} irq_table_lock;
static uint32_t g_irq_count = 0U;
static uint32_t g_irq_overflow_count = 0U;

static int irq_is_ppi(uint32_t intid) {
    return intid >= IRQ_PPI_FIRST && intid <= IRQ_PPI_LAST;
}

void irq_init(void) {
    spinlock_init(&irq_table_lock.lock);
    for (uint32_t i = 0; i < IRQ_DIRECT_MAX; i++) {
        g_irq_head[i] = 0U;
    }
    for (uint32_t i = 0; i < IRQ_MAX_HANDLERS; i++) {
        g_irq_slots[i] = (IrqSlot){
            .handler = NULL,
            .ctx = NULL,
            .intid = 0U,
            .next = -1,
        };
    }
    __atomic_store_n(&g_irq_count, 0U, __ATOMIC_RELEASE);
    __atomic_store_n(&g_irq_overflow_count, 0U, __ATOMIC_RELEASE);
}

int irq_register(uint32_t intid, irq_handler_fn handler, void* ctx) {
    if (!handler) return -1;

    uint64_t irq_state = spinlock_acquire_irqsave(&irq_table_lock.lock);

    // A PPI is per-CPU even though its INTID is shared. Secondary CPUs may
    // repeat the primary CPU's registration, but never replace its callback.
    // SPIs support shared handler chains (e.g., PCIe INTx swizzling), while
    // rejecting duplicate (handler, ctx) pairs on the same line.
    uint32_t chain_count = 0U;
    int32_t tail_slot = -1;
    if (intid < IRQ_DIRECT_MAX) {
        uint8_t head = g_irq_head[intid];
        int32_t slot = (head != 0U) ? ((int32_t)head - 1) : -1;
        while (slot >= 0) {
            if (irq_is_ppi(intid)) {
                int result = g_irq_slots[slot].handler == handler ? 0 : -1;
                spinlock_release(&irq_table_lock.lock);
                spinlock_irq_restore(irq_state);
                return result;
            }
            if (g_irq_slots[slot].handler == handler
                && g_irq_slots[slot].ctx == ctx) {
                spinlock_release(&irq_table_lock.lock);
                spinlock_irq_restore(irq_state);
                return -1;
            }
            tail_slot = slot;
            chain_count++;
            slot = g_irq_slots[slot].next;
        }
    } else {
        for (uint32_t i = 0; i < g_irq_count; i++) {
            if (g_irq_slots[i].intid != intid) continue;
            if (g_irq_slots[i].handler == handler
                && g_irq_slots[i].ctx == ctx) {
                spinlock_release(&irq_table_lock.lock);
                spinlock_irq_restore(irq_state);
                return -1;
            }
            chain_count++;
        }
    }

    if (g_irq_count >= IRQ_MAX_HANDLERS || chain_count >= IRQ_SHARED_CHAIN_MAX) {
        spinlock_release(&irq_table_lock.lock);
        spinlock_irq_restore(irq_state);
        return -1;
    }

    uint32_t new_slot = g_irq_count;
    g_irq_slots[new_slot].intid = intid;
    g_irq_slots[new_slot].handler = handler;
    g_irq_slots[new_slot].ctx = ctx;
    g_irq_slots[new_slot].next = -1;
    __atomic_store_n(&g_irq_count, new_slot + 1U, __ATOMIC_RELEASE);

    if (intid < IRQ_DIRECT_MAX) {
        if (tail_slot < 0) {
            __atomic_store_n(&g_irq_head[intid], (uint8_t)(new_slot + 1U),
                             __ATOMIC_RELEASE);
        } else {
            __atomic_store_n(&g_irq_slots[tail_slot].next, (int32_t)new_slot,
                             __ATOMIC_RELEASE);
        }
    } else {
        __atomic_store_n(&g_irq_overflow_count, g_irq_overflow_count + 1U,
                         __ATOMIC_RELEASE);
    }

    spinlock_release(&irq_table_lock.lock);
    spinlock_irq_restore(irq_state);
    return 0;
}

void irq_dispatch(uint32_t intid) {
    if (intid < IRQ_DIRECT_MAX) {
        uint8_t head = __atomic_load_n(&g_irq_head[intid], __ATOMIC_ACQUIRE);
        if (head == 0U) return;
        int32_t slot = (int32_t)head - 1;
        while (slot >= 0) {
            irq_handler_fn fn = g_irq_slots[slot].handler;
            void* ctx = g_irq_slots[slot].ctx;
            if (fn) fn(intid, ctx);
            slot = __atomic_load_n(&g_irq_slots[slot].next, __ATOMIC_ACQUIRE);
        }
        return;
    }

    if (__atomic_load_n(&g_irq_overflow_count, __ATOMIC_ACQUIRE) == 0U) {
        return;
    }
    uint32_t count = __atomic_load_n(&g_irq_count, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < count; i++) {
        if (g_irq_slots[i].intid == intid && g_irq_slots[i].handler) {
            g_irq_slots[i].handler(intid, g_irq_slots[i].ctx);
        }
    }
}

int irq_has_handler(uint32_t intid) {
    if (intid < IRQ_DIRECT_MAX) {
        return __atomic_load_n(&g_irq_head[intid], __ATOMIC_ACQUIRE) != 0U;
    }
    if (__atomic_load_n(&g_irq_overflow_count, __ATOMIC_ACQUIRE) == 0U) {
        return 0;
    }
    uint32_t count = __atomic_load_n(&g_irq_count, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < count; i++) {
        if (g_irq_slots[i].intid == intid) return 1;
    }
    return 0;
}
