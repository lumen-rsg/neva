#include "timekeeping.h"

#include <limits.h>
#include <stddef.h>
#include <stdint.h>

#define MILLISECONDS_PER_SECOND 1000U
#define NANOSECONDS_PER_SECOND 1000000000ULL
#define NANOSECONDS_PER_MILLISECOND 1000000ULL

static uint64_t g_frequency_hz;
static uint64_t g_epoch;
static TimeCounterReader g_counter_reader;
static uint64_t g_realtime_epoch_sec;
static uint64_t g_realtime_anchor_ns;
static int g_realtime_valid;
static uint32_t g_realtime_seq;

static uint64_t saturating_add(uint64_t left, uint64_t right) {
    if (right > UINT64_MAX - left) return UINT64_MAX;
    return left + right;
}

int timekeeping_init(uint64_t frequency_hz, uint64_t epoch,
                     TimeCounterReader reader) {
    // CNTFRQ_EL0 is architecturally a 32-bit frequency register. Requiring at
    // least 1 kHz also guarantees that a 1 ms scheduler quantum is representable.
    if (!reader || frequency_hz < MILLISECONDS_PER_SECOND
        || frequency_hz > UINT32_MAX) {
        return -1;
    }

    g_frequency_hz = frequency_hz;
    g_epoch = epoch;
    g_counter_reader = reader;
    g_realtime_epoch_sec = 0;
    g_realtime_anchor_ns = 0;
    g_realtime_valid = 0;
    __atomic_store_n(&g_realtime_seq, 0U, __ATOMIC_RELEASE);
    return 0;
}

uint64_t timekeeping_frequency(void) {
    return g_frequency_hz;
}

uint64_t timekeeping_epoch_ticks(void) {
    return g_epoch;
}

uint64_t timekeeping_monotonic_ticks(void) {
    if (!g_counter_reader) return 0;
    return g_counter_reader();
}

uint64_t timekeeping_uptime_ticks(void) {
    // Unsigned subtraction preserves elapsed ticks across one counter wrap.
    return timekeeping_monotonic_ticks() - g_epoch;
}

uint64_t timekeeping_ticks_from_ms(uint64_t milliseconds) {
    if (g_frequency_hz == 0) return 0;

    uint64_t seconds = milliseconds / MILLISECONDS_PER_SECOND;
    uint64_t remainder_ms = milliseconds % MILLISECONDS_PER_SECOND;
    if (seconds > UINT64_MAX / g_frequency_hz) return INT64_MAX;

    uint64_t ticks = seconds * g_frequency_hz;
    uint64_t fractional = remainder_ms * g_frequency_hz;
    fractional = (fractional + MILLISECONDS_PER_SECOND - 1)
        / MILLISECONDS_PER_SECOND;
    ticks = saturating_add(ticks, fractional);

    // Signed-difference deadline comparison is unambiguous for intervals less
    // than half of the 64-bit counter range.
    return ticks > INT64_MAX ? INT64_MAX : ticks;
}

uint64_t timekeeping_deadline_after_ms(uint64_t milliseconds) {
    return timekeeping_monotonic_ticks()
        + timekeeping_ticks_from_ms(milliseconds);
}

int timekeeping_deadline_reached(uint64_t now, uint64_t deadline) {
    return (int64_t)(now - deadline) >= 0;
}

uint64_t timekeeping_uptime_ms(void) {
    if (g_frequency_hz == 0) return 0;

    uint64_t ticks = timekeeping_uptime_ticks();
    uint64_t seconds = ticks / g_frequency_hz;
    uint64_t remainder = ticks % g_frequency_hz;
    if (seconds > UINT64_MAX / MILLISECONDS_PER_SECOND) return UINT64_MAX;

    return seconds * MILLISECONDS_PER_SECOND
        + (remainder * MILLISECONDS_PER_SECOND) / g_frequency_hz;
}

uint64_t timekeeping_monotonic_ns(void) {
    if (g_frequency_hz == 0) return 0;

    uint64_t ticks = timekeeping_uptime_ticks();
    uint64_t seconds = ticks / g_frequency_hz;
    uint64_t remainder = ticks % g_frequency_hz;
    if (seconds > UINT64_MAX / NANOSECONDS_PER_SECOND) return UINT64_MAX;

    return seconds * NANOSECONDS_PER_SECOND
        + (remainder * NANOSECONDS_PER_SECOND) / g_frequency_hz;
}

uint64_t timekeeping_deadline_after_ms_ns(uint64_t milliseconds) {
    uint64_t now = timekeeping_monotonic_ns();
    if (milliseconds > UINT64_MAX / NANOSECONDS_PER_MILLISECOND) {
        return UINT64_MAX;
    }
    return saturating_add(now, milliseconds * NANOSECONDS_PER_MILLISECOND);
}

int timekeeping_set_realtime_anchor(uint64_t epoch_seconds) {
    if (g_frequency_hz == 0) return -1;
    if (epoch_seconds > UINT64_MAX / NANOSECONDS_PER_SECOND) return -1;

    uint32_t seq = __atomic_load_n(&g_realtime_seq, __ATOMIC_RELAXED);
    __atomic_store_n(&g_realtime_seq, seq + 1U, __ATOMIC_RELEASE);
    __atomic_thread_fence(__ATOMIC_ACQ_REL);
    g_realtime_epoch_sec = epoch_seconds;
    g_realtime_anchor_ns = timekeeping_monotonic_ns();
    g_realtime_valid = 1;
    __atomic_store_n(&g_realtime_seq, seq + 2U, __ATOMIC_RELEASE);
    return 0;
}

int timekeeping_realtime_valid(void) {
    for (;;) {
        uint32_t seq1 = __atomic_load_n(&g_realtime_seq, __ATOMIC_ACQUIRE);
        if ((seq1 & 1U) != 0U) continue;
        int valid = g_realtime_valid;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        uint32_t seq2 = __atomic_load_n(&g_realtime_seq, __ATOMIC_RELAXED);
        if (seq1 == seq2) return valid;
    }
}

uint64_t timekeeping_realtime_ns(void) {
    int valid = 0;
    uint64_t epoch_sec = 0;
    uint64_t anchor_ns = 0;
    for (;;) {
        uint32_t seq1 = __atomic_load_n(&g_realtime_seq, __ATOMIC_ACQUIRE);
        if ((seq1 & 1U) != 0U) continue;
        valid = g_realtime_valid;
        epoch_sec = g_realtime_epoch_sec;
        anchor_ns = g_realtime_anchor_ns;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        uint32_t seq2 = __atomic_load_n(&g_realtime_seq, __ATOMIC_RELAXED);
        if (seq1 == seq2) break;
    }

    if (!valid) return 0;

    uint64_t now_ns = timekeeping_monotonic_ns();
    uint64_t delta_ns = (now_ns >= anchor_ns) ? (now_ns - anchor_ns) : 0;
    return saturating_add(epoch_sec * NANOSECONDS_PER_SECOND, delta_ns);
}
