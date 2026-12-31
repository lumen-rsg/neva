#pragma once

#include <stdint.h>

typedef struct {
    volatile uint32_t lock;
} SpinLock;

static inline void spinlock_init(SpinLock* l) {
    l->lock = 0;
}

#if !defined(NEVA_HOST_TEST) && defined(__STDC_HOSTED__) && __STDC_HOSTED__ == 0 \
    && defined(__aarch64__) && !defined(NEVA_SPINLOCK_IMPL)

void spinlock_acquire_slow(SpinLock* l);
uint64_t spinlock_acquire_irqsave(SpinLock* l);
void spinlock_irq_restore_unmask(void);
void spinlock_release_irqrestore(SpinLock* l, uint64_t daif_state);

static inline void spinlock_acquire(SpinLock* l) {
    uint32_t expected = 0U;
    if (__builtin_expect(
            __atomic_compare_exchange_n(&l->lock, &expected, 1U, 0,
                                        __ATOMIC_ACQUIRE, __ATOMIC_RELAXED),
            1)) {
        return;
    }
    spinlock_acquire_slow(l);
}

static inline void spinlock_release(SpinLock* l) {
    __atomic_store_n(&l->lock, 0U, __ATOMIC_RELEASE);
}

static inline void spinlock_irq_restore(uint64_t daif_state) {
    if (__builtin_expect((daif_state & (1ULL << 7)) == 0ULL, 1)) {
        spinlock_irq_restore_unmask();
    }
}

#else

void spinlock_acquire(SpinLock* l);
void spinlock_release(SpinLock* l);

// Acquire the lock with IRQs disabled. Returns the previous DAIF state
// which must be passed to spinlock_irq_restore().
uint64_t spinlock_acquire_irqsave(SpinLock* l);
void spinlock_irq_restore(uint64_t daif_state);
#ifdef NEVA_SPINLOCK_IMPL
void spinlock_acquire_slow(SpinLock* l);
void spinlock_irq_restore_unmask(void);
void spinlock_release_irqrestore(SpinLock* l, uint64_t daif_state);
#else
static inline void spinlock_release_irqrestore(SpinLock* l, uint64_t daif_state) {
    spinlock_release(l);
    spinlock_irq_restore(daif_state);
}
#endif

#endif
