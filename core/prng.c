//
// xorshift64 PRNG for Neva OS
// Used for ASLR load-address randomization.
//

#include "prng.h"

static uint64_t prng_state;

void prng_seed(uint64_t seed) {
    // xorshift64 cannot start with state 0 — use a fallback
    prng_state = (seed != 0) ? seed : 0x123456789ABCDEF0ULL;
}

uint64_t prng_next(void) {
    uint64_t x = prng_state;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    prng_state = x;
    return x;
}

uint64_t prng_range(uint64_t lo, uint64_t hi) {
    if (hi <= lo) return lo;
    uint64_t range = hi - lo;
    uint64_t r = prng_next();
    return lo + (r % range);
}

uint64_t prng_range_aligned(uint64_t lo, uint64_t hi, uint64_t alignment) {
    // Round lo up to alignment
    lo = (lo + alignment - 1) & ~(alignment - 1);
    // Round hi down to alignment
    hi = hi & ~(alignment - 1);
    if (hi <= lo) return lo;
    uint64_t range = (hi - lo) / alignment;
    uint64_t r = prng_next();
    return lo + (r % range) * alignment;
}
