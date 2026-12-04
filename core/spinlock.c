#include "spinlock.h"

void spinlock_acquire(SpinLock* l) {
    while (__atomic_exchange_n(&l->lock, 1U, __ATOMIC_ACQUIRE) != 0) {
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
