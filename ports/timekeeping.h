#pragma once

#include <stdint.h>

typedef uint64_t (*TimeCounterReader)(void);

// Initialize the system-wide monotonic clock from one architectural counter.
// The counter must be shared by every CPU and advance at frequency_hz.
int timekeeping_init(uint64_t frequency_hz, uint64_t epoch,
                     TimeCounterReader reader);

uint64_t timekeeping_frequency(void);
uint64_t timekeeping_epoch_ticks(void);
uint64_t timekeeping_monotonic_ticks(void);
uint64_t timekeeping_uptime_ticks(void);
uint64_t timekeeping_uptime_ms(void);
uint64_t timekeeping_monotonic_ns(void);
uint64_t timekeeping_deadline_after_ms_ns(uint64_t milliseconds);
int timekeeping_set_realtime_anchor(uint64_t epoch_seconds);
int timekeeping_realtime_valid(void);
uint64_t timekeeping_realtime_ns(void);

// Deadlines use the architectural counter domain, not timer-interrupt counts.
uint64_t timekeeping_ticks_from_ms(uint64_t milliseconds);
uint64_t timekeeping_deadline_after_ms(uint64_t milliseconds);
int timekeeping_deadline_reached(uint64_t now, uint64_t deadline);
