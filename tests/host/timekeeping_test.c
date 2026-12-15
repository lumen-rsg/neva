#include "timekeeping.h"

#include <limits.h>
#include <stdint.h>
#include <stdio.h>

static uint64_t counter;

static uint64_t read_counter(void) {
    return counter;
}

static int expect(int condition, const char* message) {
    if (condition) return 0;
    fprintf(stderr, "timekeeping_test: %s\n", message);
    return 1;
}

int main(void) {
    int failures = 0;
    failures += expect(timekeeping_init(999, 0, read_counter) < 0,
                       "accepted a sub-kHz counter");
    failures += expect(timekeeping_init((uint64_t)UINT32_MAX + 1, 0,
                                        read_counter) < 0,
                       "accepted a frequency wider than CNTFRQ");
    failures += expect(timekeeping_init(62500000, 100, NULL) < 0,
                       "accepted a missing counter reader");

    counter = 100;
    failures += expect(timekeeping_init(62500000, counter, read_counter) == 0,
                       "rejected a valid architectural counter");
    failures += expect(timekeeping_epoch_ticks() == counter,
                       "did not preserve boot epoch ticks");
    failures += expect(timekeeping_ticks_from_ms(1) == 62500,
                       "did not derive the 1 ms quantum from frequency");
    failures += expect(timekeeping_ticks_from_ms(1501) == 93812500,
                       "millisecond conversion is inaccurate");

    counter += 62500000 + 31250000;
    failures += expect(timekeeping_uptime_ms() == 1500,
                       "uptime is not counter-derived");
    failures += expect(timekeeping_monotonic_ns() == 1500000000ULL,
                       "monotonic nanoseconds are not counter-derived");
    failures += expect(timekeeping_deadline_after_ms_ns(20) == 1520000000ULL,
                       "nanosecond deadline conversion is inaccurate");

    counter = UINT64_MAX - 10;
    failures += expect(timekeeping_init(1000, counter, read_counter) == 0,
                       "could not reinitialize test clock");
    uint64_t deadline = timekeeping_deadline_after_ms(20);
    failures += expect(deadline == 9, "deadline did not wrap naturally");
    failures += expect(!timekeeping_deadline_reached(UINT64_MAX - 1, deadline),
                       "deadline fired before wrapped target");
    failures += expect(timekeeping_deadline_reached(9, deadline),
                       "deadline did not fire at wrapped target");
    failures += expect(timekeeping_ticks_from_ms(UINT64_MAX) == INT64_MAX,
                       "oversized deadline interval was not clamped");

    counter = 0;
    failures += expect(timekeeping_init(1001, 0, read_counter) == 0,
                       "rejected a non-round frequency");
    failures += expect(timekeeping_ticks_from_ms(1) == 2,
                       "fractional quantum was not rounded up");
    failures += expect(!timekeeping_realtime_valid(),
                       "realtime was valid before anchor");
    failures += expect(timekeeping_realtime_ns() == 0,
                       "realtime_ns was non-zero before anchor");

    counter = 0;
    failures += expect(timekeeping_init(1000, 0, read_counter) == 0,
                       "could not reinitialize clock for realtime test");
    counter = 500; // 500 ms monotonic at anchor time
    failures += expect(timekeeping_set_realtime_anchor(1796601600ULL) == 0,
                       "rejected valid realtime anchor");
    failures += expect(timekeeping_realtime_valid(),
                       "realtime not marked valid after anchor");
    counter = 1750; // +1250 ms elapsed since anchor
    failures += expect(timekeeping_realtime_ns() ==
                           1796601601ULL * 1000000000ULL + 250000000ULL,
                       "realtime_ns did not advance by monotonic delta");
    failures += expect(timekeeping_set_realtime_anchor(UINT64_MAX) < 0,
                       "accepted overflowing realtime epoch");

    if (failures != 0) return 1;
    puts("timekeeping_test: PASS");
    return 0;
}
