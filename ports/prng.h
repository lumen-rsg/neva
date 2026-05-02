//
// Pseudo-Random Number Generator Interface for Neva OS
// xorshift64 — fast, non-cryptographic PRNG for ASLR and kernel use.
//

#pragma once
#include <stdint.h>

// Seed the PRNG state. Should be called once at boot with an entropy source.
void prng_seed(uint64_t seed);

// Return the next pseudo-random 64-bit value.
uint64_t prng_next(void);

// Return a random value in [lo, hi) using rejection sampling.
uint64_t prng_range(uint64_t lo, uint64_t hi);

// Return a random value in [lo, hi) aligned to the given alignment.
// alignment must be a power of two.
uint64_t prng_range_aligned(uint64_t lo, uint64_t hi, uint64_t alignment);
