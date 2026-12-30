#include "spinlock.h"

void spinlock_acquire(SpinLock* l) {
    uint32_t tmp;
    __asm__ volatile(
        "sevl\n"
        "1: wfe\n"
        "2: ldaxr %w[tmp], [%[addr]]\n"
        "cbnz  %w[tmp], 1b\n"
        "stxr  %w[tmp], %w[one], [%[addr]]\n"
        "cbnz  %w[tmp], 2b\n"
        : [tmp] "=&r"(tmp)
        : [addr] "r"(&l->lock), [one] "r"(1U)
        : "memory"
    );
}

void spinlock_release(SpinLock* l) {
    __asm__ volatile("stlr %w0, [%1]" :: "r"(0U), "r"(&l->lock) : "memory");
    __asm__ volatile("sev" ::: "memory");
}

uint64_t spinlock_acquire_irqsave(SpinLock* l) {
    uint64_t daif;
    __asm__ volatile("mrs %0, daif" : "=r"(daif));
    __asm__ volatile("msr daifset, #2" ::: "memory");
    spinlock_acquire(l);
    return daif;
}

void spinlock_irq_restore(uint64_t daif_state) {
    // Only unmask IRQs if they were unmasked before we entered the lock
    if ((daif_state & (1ULL << 7)) == 0) {
        __asm__ volatile("msr daifclr, #2" ::: "memory");
    }
}

// Freestanding ARMv8.0 LL/SC outline atomic helpers required when linking
// -nostdlib without libgcc.a under GCC's default -moutline-atomics.
#define DEFINE_AARCH64_LDADD(NAME, TYPE, LD, ST, W) \
    TYPE NAME(TYPE val, volatile TYPE* ptr); \
    TYPE NAME(TYPE val, volatile TYPE* ptr) { \
        TYPE old_val, next_val; \
        uint32_t status; \
        __asm__ volatile( \
            "1: " LD " %" W "[old], [%[ptr]]\n" \
            "add %" W "[next], %" W "[old], %" W "[val]\n" \
            ST " %w[st], %" W "[next], [%[ptr]]\n" \
            "cbnz %w[st], 1b\n" \
            : [old] "=&r"(old_val), [next] "=&r"(next_val), [st] "=&r"(status) \
            : [ptr] "r"(ptr), [val] "r"(val) \
            : "memory"); \
        return old_val; \
    }

#define DEFINE_AARCH64_SWP(NAME, TYPE, LD, ST, W) \
    TYPE NAME(TYPE val, volatile TYPE* ptr); \
    TYPE NAME(TYPE val, volatile TYPE* ptr) { \
        TYPE old_val; \
        uint32_t status; \
        __asm__ volatile( \
            "1: " LD " %" W "[old], [%[ptr]]\n" \
            ST " %w[st], %" W "[val], [%[ptr]]\n" \
            "cbnz %w[st], 1b\n" \
            : [old] "=&r"(old_val), [st] "=&r"(status) \
            : [ptr] "r"(ptr), [val] "r"(val) \
            : "memory"); \
        return old_val; \
    }

#define DEFINE_AARCH64_CAS(NAME, TYPE, EXP_TYPE, MASK, LD, ST, W) \
    TYPE NAME(TYPE expected, TYPE desired, volatile TYPE* ptr); \
    TYPE NAME(TYPE expected, TYPE desired, volatile TYPE* ptr) { \
        TYPE old_val; \
        uint32_t status; \
        EXP_TYPE exp = ((EXP_TYPE)expected) & (MASK); \
        __asm__ volatile( \
            "1: " LD " %" W "[old], [%[ptr]]\n" \
            "cmp %" W "[old], %" W "[exp]\n" \
            "b.ne 2f\n" \
            ST " %w[st], %" W "[des], [%[ptr]]\n" \
            "cbnz %w[st], 1b\n" \
            "b 3f\n" \
            "2: clrex\n" \
            "3:\n" \
            : [old] "=&r"(old_val), [st] "=&r"(status) \
            : [ptr] "r"(ptr), [exp] "r"(exp), [des] "r"(desired) \
            : "cc", "memory"); \
        return old_val; \
    }

DEFINE_AARCH64_LDADD(__aarch64_ldadd4_relax, uint32_t, "ldxr", "stxr", "w")
DEFINE_AARCH64_LDADD(__aarch64_ldadd4_acq, uint32_t, "ldaxr", "stxr", "w")
DEFINE_AARCH64_LDADD(__aarch64_ldadd4_rel, uint32_t, "ldxr", "stlxr", "w")
DEFINE_AARCH64_LDADD(__aarch64_ldadd4_acq_rel, uint32_t, "ldaxr", "stlxr", "w")
DEFINE_AARCH64_LDADD(__aarch64_ldadd8_relax, uint64_t, "ldxr", "stxr", "")
DEFINE_AARCH64_LDADD(__aarch64_ldadd8_acq, uint64_t, "ldaxr", "stxr", "")
DEFINE_AARCH64_LDADD(__aarch64_ldadd8_rel, uint64_t, "ldxr", "stlxr", "")
DEFINE_AARCH64_LDADD(__aarch64_ldadd8_acq_rel, uint64_t, "ldaxr", "stlxr", "")

DEFINE_AARCH64_SWP(__aarch64_swp1_relax, uint8_t, "ldxrb", "stxrb", "w")
DEFINE_AARCH64_SWP(__aarch64_swp1_acq, uint8_t, "ldaxrb", "stxrb", "w")
DEFINE_AARCH64_SWP(__aarch64_swp1_rel, uint8_t, "ldxrb", "stlxrb", "w")
DEFINE_AARCH64_SWP(__aarch64_swp1_acq_rel, uint8_t, "ldaxrb", "stlxrb", "w")
DEFINE_AARCH64_SWP(__aarch64_swp4_relax, uint32_t, "ldxr", "stxr", "w")
DEFINE_AARCH64_SWP(__aarch64_swp4_acq, uint32_t, "ldaxr", "stxr", "w")
DEFINE_AARCH64_SWP(__aarch64_swp4_rel, uint32_t, "ldxr", "stlxr", "w")
DEFINE_AARCH64_SWP(__aarch64_swp4_acq_rel, uint32_t, "ldaxr", "stlxr", "w")
DEFINE_AARCH64_SWP(__aarch64_swp8_relax, uint64_t, "ldxr", "stxr", "")
DEFINE_AARCH64_SWP(__aarch64_swp8_acq, uint64_t, "ldaxr", "stxr", "")
DEFINE_AARCH64_SWP(__aarch64_swp8_rel, uint64_t, "ldxr", "stlxr", "")
DEFINE_AARCH64_SWP(__aarch64_swp8_acq_rel, uint64_t, "ldaxr", "stlxr", "")

DEFINE_AARCH64_CAS(__aarch64_cas1_relax, uint8_t, uint32_t, 0xFFU, "ldxrb", "stxrb", "w")
DEFINE_AARCH64_CAS(__aarch64_cas1_acq, uint8_t, uint32_t, 0xFFU, "ldaxrb", "stxrb", "w")
DEFINE_AARCH64_CAS(__aarch64_cas1_rel, uint8_t, uint32_t, 0xFFU, "ldxrb", "stlxrb", "w")
DEFINE_AARCH64_CAS(__aarch64_cas1_acq_rel, uint8_t, uint32_t, 0xFFU, "ldaxrb", "stlxrb", "w")
DEFINE_AARCH64_CAS(__aarch64_cas4_relax, uint32_t, uint32_t, 0xFFFFFFFFU, "ldxr", "stxr", "w")
DEFINE_AARCH64_CAS(__aarch64_cas4_acq, uint32_t, uint32_t, 0xFFFFFFFFU, "ldaxr", "stxr", "w")
DEFINE_AARCH64_CAS(__aarch64_cas4_rel, uint32_t, uint32_t, 0xFFFFFFFFU, "ldxr", "stlxr", "w")
DEFINE_AARCH64_CAS(__aarch64_cas4_acq_rel, uint32_t, uint32_t, 0xFFFFFFFFU, "ldaxr", "stlxr", "w")
DEFINE_AARCH64_CAS(__aarch64_cas8_relax, uint64_t, uint64_t, 0xFFFFFFFFFFFFFFFFULL, "ldxr", "stxr", "")
DEFINE_AARCH64_CAS(__aarch64_cas8_acq, uint64_t, uint64_t, 0xFFFFFFFFFFFFFFFFULL, "ldaxr", "stxr", "")
DEFINE_AARCH64_CAS(__aarch64_cas8_rel, uint64_t, uint64_t, 0xFFFFFFFFFFFFFFFFULL, "ldxr", "stlxr", "")
DEFINE_AARCH64_CAS(__aarch64_cas8_acq_rel, uint64_t, uint64_t, 0xFFFFFFFFFFFFFFFFULL, "ldaxr", "stlxr", "")
