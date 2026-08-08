#include "spinlock.h"

void spinlock_acquire(SpinLock* l) {
#if defined(__aarch64__) && !defined(NEVA_HOST_TEST)
    for (;;) {
        uint32_t tmp;
        __asm__ volatile(
            "ldaxr %w[tmp], [%[addr]]\n"
            "cbnz  %w[tmp], 1f\n"
            "stxr  %w[tmp], %w[one], [%[addr]]\n"
            "cbnz  %w[tmp], 1f\n"
            "mov   %w[tmp], #0\n"
            "1:\n"
            : [tmp] "=&r"(tmp)
            : [addr] "r"(&l->lock), [one] "r"(1U)
            : "memory"
        );
        if (tmp == 0) return;
        __asm__ volatile("wfe" ::: "memory");
    }
#else
    while (__atomic_exchange_n(&l->lock, 1U, __ATOMIC_ACQUIRE) != 0) {
    }
#endif
}

void spinlock_release(SpinLock* l) {
#if defined(__aarch64__) && !defined(NEVA_HOST_TEST)
    __asm__ volatile("stlr %w0, [%1]" :: "r"(0U), "r"(&l->lock) : "memory");
    __asm__ volatile("sev" ::: "memory");
#else
    __atomic_store_n(&l->lock, 0U, __ATOMIC_RELEASE);
#endif
}

uint64_t spinlock_acquire_irqsave(SpinLock* l) {
#if defined(__aarch64__) && !defined(NEVA_HOST_TEST)
    uint64_t daif;
    __asm__ volatile("mrs %0, daif" : "=r"(daif));
    __asm__ volatile("msr daifset, #4" ::: "memory");  // Mask IRQ (bit 2 = I)
    spinlock_acquire(l);
    return daif;
#else
    spinlock_acquire(l);
    return 0;
#endif
}

void spinlock_irq_restore(uint64_t daif_state) {
#if defined(__aarch64__) && !defined(NEVA_HOST_TEST)
    // Only unmask IRQs if they were unmasked before we entered the lock
    if ((daif_state & (1ULL << 7)) == 0) {
        __asm__ volatile("msr daifclr, #4" ::: "memory");  // Unmask IRQ (bit 2 = I)
    }
#else
    (void)daif_state;
#endif
}
