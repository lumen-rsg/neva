#pragma once

#include <stdint.h>

typedef struct {
    volatile uint32_t lock;
} SpinLock;

static inline void spinlock_init(SpinLock* l) {
    l->lock = 0;
}

void spinlock_acquire(SpinLock* l);
void spinlock_release(SpinLock* l);

// Acquire the lock with IRQs disabled. Returns the previous DAIF state
// which must be passed to spinlock_irq_restore().
uint64_t spinlock_acquire_irqsave(SpinLock* l);
void spinlock_irq_restore(uint64_t daif_state);
