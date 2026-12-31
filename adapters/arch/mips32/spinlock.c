#include "spinlock.h"

static inline uint32_t read_cp0_status(void) {
    uint32_t status;
    __asm__ volatile("mfc0 %0, $12" : "=r"(status));
    return status;
}

static inline void write_cp0_status(uint32_t status) {
    __asm__ volatile(
        "mtc0 %0, $12\n"
        "sll $zero, $zero, 1\n"
        "sll $zero, $zero, 1\n"
        "sll $zero, $zero, 1\n"
        "sll $zero, $zero, 1\n"
        :: "r"(status) : "memory"
    );
}

void spinlock_acquire(SpinLock* l) {
    uint32_t tmp;
    uint32_t loaded;
    for (;;) {
        __asm__ volatile(
            ".set push\n"
            ".set noreorder\n"
            "1:\n"
            "ll   %[loaded], 0(%[addr])\n"
            "bnez %[loaded], 2f\n"
            "li   %[tmp], 1\n"
            "sc   %[tmp], 0(%[addr])\n"
            "beqz %[tmp], 1b\n"
            "nop\n"
            "sync\n"
            "2:\n"
            ".set pop\n"
            : [loaded] "=&r"(loaded), [tmp] "=&r"(tmp)
            : [addr] "r"(&l->lock)
            : "memory"
        );
        if (loaded == 0U) {
            return;
        }
    }
}

void spinlock_release(SpinLock* l) {
    // Release semantics only require a leading sync before clearing the lock.
    __asm__ volatile("sync" ::: "memory");
    l->lock = 0U;
}

uint64_t spinlock_acquire_irqsave(SpinLock* l) {
    uint32_t status = read_cp0_status();
    if ((status & 1U) != 0U) {
        write_cp0_status(status & ~1U);
    }
    spinlock_acquire(l);
    return (uint64_t)status;
}

void spinlock_irq_restore(uint64_t state) {
    if ((state & 1ULL) != 0ULL) {
        uint32_t status = read_cp0_status();
        write_cp0_status(status | 1U);
    }
}
