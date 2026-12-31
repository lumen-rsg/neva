#define NEVA_SPINLOCK_IMPL 1
#include "spinlock.h"

static inline int arm64_spinlock_try_fast(SpinLock* l) {
    uint32_t old;
#ifdef __ARM_FEATURE_ATOMICS
    __asm__ volatile(
        "swpa %w[one], %w[old], [%[addr]]\n"
        : [old] "=&r"(old)
        : [addr] "r"(&l->lock), [one] "r"(1U)
        : "memory");
    return old == 0U;
#else
    uint32_t status;
    __asm__ volatile(
        "1: ldaxr %w[old], [%[addr]]\n"
        "cbnz  %w[old], 2f\n"
        "stxr  %w[st], %w[one], [%[addr]]\n"
        "cbnz  %w[st], 1b\n"
        "2:\n"
        : [old] "=&r"(old), [st] "=&r"(status)
        : [addr] "r"(&l->lock), [one] "r"(1U)
        : "memory");
    return old == 0U;
#endif
}

// Contended wait loop: arms the local exclusive monitor via ldxr before wfe so
// the lock holder's store-release (stlr) clears the monitor and wakes waiting
// PEs without needing a global broadcast sev.
[[gnu::noinline, gnu::cold]] void spinlock_acquire_slow(SpinLock* l) {
    uint32_t tmp;
    for (;;) {
        __asm__ volatile(
            "1: ldxr %w[tmp], [%[addr]]\n"
            "cbz  %w[tmp], 2f\n"
            "wfe\n"
            "b    1b\n"
            "2:\n"
            : [tmp] "=&r"(tmp)
            : [addr] "r"(&l->lock)
            : "memory");
        if (arm64_spinlock_try_fast(l)) {
            return;
        }
    }
}

void spinlock_acquire(SpinLock* l) {
    if (__builtin_expect(arm64_spinlock_try_fast(l), 1)) {
        return;
    }
    spinlock_acquire_slow(l);
}

void spinlock_release(SpinLock* l) {
    // On ARMv8, stlr clears remote exclusive monitors watching &l->lock and
    // sets their event registers directly, avoiding a broadcast sev storm.
    __asm__ volatile("stlr %w0, [%1]" :: "r"(0U), "r"(&l->lock) : "memory");
}

uint64_t spinlock_acquire_irqsave(SpinLock* l) {
    uint64_t daif;
    __asm__ volatile(
        "mrs %0, daif\n"
        "tbnz %0, #7, 1f\n"
        "msr daifset, #2\n"
        "1:\n"
        : "=&r"(daif)
        :
        : "memory");
    if (__builtin_expect(!arm64_spinlock_try_fast(l), 0)) {
        spinlock_acquire_slow(l);
    }
    return daif;
}

void spinlock_irq_restore_unmask(void) {
    __asm__ volatile("msr daifclr, #2" ::: "memory");
}

void spinlock_irq_restore(uint64_t daif_state) {
    // Only unmask IRQs if they were unmasked before we entered the lock
    if ((daif_state & (1ULL << 7)) == 0) {
        __asm__ volatile("msr daifclr, #2" ::: "memory");
    }
}

void spinlock_release_irqrestore(SpinLock* l, uint64_t daif_state) {
    __asm__ volatile("stlr %w0, [%1]" :: "r"(0U), "r"(&l->lock) : "memory");
    if ((daif_state & (1ULL << 7)) == 0) {
        __asm__ volatile("msr daifclr, #2" ::: "memory");
    }
}

// Freestanding ARM64 outline atomic helpers required when linking
// -nostdlib without libgcc.a under GCC's default -moutline-atomics.
// Uses ARMv8.1 LSE instructions when __ARM_FEATURE_ATOMICS is enabled,
// falling back to ARMv8.0 LL/SC otherwise.
#ifdef __ARM_FEATURE_ATOMICS
#define DEFINE_AARCH64_LDADD(NAME, TYPE, LSE_OP, LD, ST, W) \
    TYPE NAME(TYPE val, volatile TYPE* ptr); \
    TYPE NAME(TYPE val, volatile TYPE* ptr) { \
        TYPE old_val; \
        __asm__ volatile( \
            LSE_OP " %" W "[val], %" W "[old], [%[ptr]]\n" \
            : [old] "=&r"(old_val) \
            : [ptr] "r"(ptr), [val] "r"(val) \
            : "memory"); \
        return old_val; \
    }

#define DEFINE_AARCH64_SWP(NAME, TYPE, LSE_OP, LD, ST, W) \
    TYPE NAME(TYPE val, volatile TYPE* ptr); \
    TYPE NAME(TYPE val, volatile TYPE* ptr) { \
        TYPE old_val; \
        __asm__ volatile( \
            LSE_OP " %" W "[val], %" W "[old], [%[ptr]]\n" \
            : [old] "=&r"(old_val) \
            : [ptr] "r"(ptr), [val] "r"(val) \
            : "memory"); \
        return old_val; \
    }

#define DEFINE_AARCH64_CAS(NAME, TYPE, EXP_TYPE, MASK, LSE_OP, LD, ST, W) \
    TYPE NAME(TYPE expected, TYPE desired, volatile TYPE* ptr); \
    TYPE NAME(TYPE expected, TYPE desired, volatile TYPE* ptr) { \
        EXP_TYPE old_val = ((EXP_TYPE)expected) & (MASK); \
        __asm__ volatile( \
            LSE_OP " %" W "[old], %" W "[des], [%[ptr]]\n" \
            : [old] "+&r"(old_val) \
            : [ptr] "r"(ptr), [des] "r"(desired) \
            : "memory"); \
        return (TYPE)old_val; \
    }
#else
#define DEFINE_AARCH64_LDADD(NAME, TYPE, LSE_OP, LD, ST, W) \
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

#define DEFINE_AARCH64_SWP(NAME, TYPE, LSE_OP, LD, ST, W) \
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

#define DEFINE_AARCH64_CAS(NAME, TYPE, EXP_TYPE, MASK, LSE_OP, LD, ST, W) \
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
#endif

DEFINE_AARCH64_LDADD(__aarch64_ldadd4_relax, uint32_t, "ldadd", "ldxr", "stxr", "w")
DEFINE_AARCH64_LDADD(__aarch64_ldadd4_acq, uint32_t, "ldadda", "ldaxr", "stxr", "w")
DEFINE_AARCH64_LDADD(__aarch64_ldadd4_rel, uint32_t, "ldaddl", "ldxr", "stlxr", "w")
DEFINE_AARCH64_LDADD(__aarch64_ldadd4_acq_rel, uint32_t, "ldaddal", "ldaxr", "stlxr", "w")
DEFINE_AARCH64_LDADD(__aarch64_ldadd8_relax, uint64_t, "ldadd", "ldxr", "stxr", "")
DEFINE_AARCH64_LDADD(__aarch64_ldadd8_acq, uint64_t, "ldadda", "ldaxr", "stxr", "")
DEFINE_AARCH64_LDADD(__aarch64_ldadd8_rel, uint64_t, "ldaddl", "ldxr", "stlxr", "")
DEFINE_AARCH64_LDADD(__aarch64_ldadd8_acq_rel, uint64_t, "ldaddal", "ldaxr", "stlxr", "")

DEFINE_AARCH64_SWP(__aarch64_swp1_relax, uint8_t, "swpb", "ldxrb", "stxrb", "w")
DEFINE_AARCH64_SWP(__aarch64_swp1_acq, uint8_t, "swpab", "ldaxrb", "stxrb", "w")
DEFINE_AARCH64_SWP(__aarch64_swp1_rel, uint8_t, "swplb", "ldxrb", "stlxrb", "w")
DEFINE_AARCH64_SWP(__aarch64_swp1_acq_rel, uint8_t, "swpalb", "ldaxrb", "stlxrb", "w")
DEFINE_AARCH64_SWP(__aarch64_swp4_relax, uint32_t, "swp", "ldxr", "stxr", "w")
DEFINE_AARCH64_SWP(__aarch64_swp4_acq, uint32_t, "swpa", "ldaxr", "stxr", "w")
DEFINE_AARCH64_SWP(__aarch64_swp4_rel, uint32_t, "swpl", "ldxr", "stlxr", "w")
DEFINE_AARCH64_SWP(__aarch64_swp4_acq_rel, uint32_t, "swpal", "ldaxr", "stlxr", "w")
DEFINE_AARCH64_SWP(__aarch64_swp8_relax, uint64_t, "swp", "ldxr", "stxr", "")
DEFINE_AARCH64_SWP(__aarch64_swp8_acq, uint64_t, "swpa", "ldaxr", "stxr", "")
DEFINE_AARCH64_SWP(__aarch64_swp8_rel, uint64_t, "swpl", "ldxr", "stlxr", "")
DEFINE_AARCH64_SWP(__aarch64_swp8_acq_rel, uint64_t, "swpal", "ldaxr", "stlxr", "")

DEFINE_AARCH64_CAS(__aarch64_cas1_relax, uint8_t, uint32_t, 0xFFU, "casb", "ldxrb", "stxrb", "w")
DEFINE_AARCH64_CAS(__aarch64_cas1_acq, uint8_t, uint32_t, 0xFFU, "casab", "ldaxrb", "stxrb", "w")
DEFINE_AARCH64_CAS(__aarch64_cas1_rel, uint8_t, uint32_t, 0xFFU, "caslb", "ldxrb", "stlxrb", "w")
DEFINE_AARCH64_CAS(__aarch64_cas1_acq_rel, uint8_t, uint32_t, 0xFFU, "casalb", "ldaxrb", "stlxrb", "w")
DEFINE_AARCH64_CAS(__aarch64_cas4_relax, uint32_t, uint32_t, 0xFFFFFFFFU, "cas", "ldxr", "stxr", "w")
DEFINE_AARCH64_CAS(__aarch64_cas4_acq, uint32_t, uint32_t, 0xFFFFFFFFU, "casa", "ldaxr", "stxr", "w")
DEFINE_AARCH64_CAS(__aarch64_cas4_rel, uint32_t, uint32_t, 0xFFFFFFFFU, "casl", "ldxr", "stlxr", "w")
DEFINE_AARCH64_CAS(__aarch64_cas4_acq_rel, uint32_t, uint32_t, 0xFFFFFFFFU, "casal", "ldaxr", "stlxr", "w")
DEFINE_AARCH64_CAS(__aarch64_cas8_relax, uint64_t, uint64_t, 0xFFFFFFFFFFFFFFFFULL, "cas", "ldxr", "stxr", "")
DEFINE_AARCH64_CAS(__aarch64_cas8_acq, uint64_t, uint64_t, 0xFFFFFFFFFFFFFFFFULL, "casa", "ldaxr", "stxr", "")
DEFINE_AARCH64_CAS(__aarch64_cas8_rel, uint64_t, uint64_t, 0xFFFFFFFFFFFFFFFFULL, "casl", "ldxr", "stlxr", "")
DEFINE_AARCH64_CAS(__aarch64_cas8_acq_rel, uint64_t, uint64_t, 0xFFFFFFFFFFFFFFFFULL, "casal", "ldaxr", "stlxr", "")
