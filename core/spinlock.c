#include "spinlock.h"

void spinlock_acquire(SpinLock* l) {
    for (;;) {
        if (__atomic_exchange_n(&l->lock, 1U, __ATOMIC_ACQUIRE) == 0U) {
            return;
        }
        while (__atomic_load_n(&l->lock, __ATOMIC_RELAXED) != 0U) {
        }
    }
}

void spinlock_release(SpinLock* l) {
    __atomic_store_n(&l->lock, 0U, __ATOMIC_RELEASE);
}

uint64_t spinlock_acquire_irqsave(SpinLock* l) {
    spinlock_acquire(l);
    return 0;
}

void spinlock_irq_restore(uint64_t daif_state) {
    (void)daif_state;
}
