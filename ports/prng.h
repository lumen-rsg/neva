//
// Cryptographic Pseudo-Random Number Generator Interface for Neva OS
// ChaCha20 fast-key-erasure CSPRNG seeded from architectural counters and
// optional hardware entropy.
//

#pragma once
#include <stddef.h>
#include <stdint.h>

#define NEVA_ENTROPY_STATUS_READY  (1U << 0)
#define NEVA_ENTROPY_STATUS_HW_RNG (1U << 1)

// Seed the PRNG state. Should be called once at boot with an entropy source.
void prng_seed(uint64_t seed);

// Attach an optional hardware entropy reader and mix initial hardware entropy
// into the CSPRNG pool. Returns 0 on success, -1 if unavailable.
typedef size_t (*PrngHwReadFn)(uint8_t* dst, size_t len);
int prng_attach_hw_rng(PrngHwReadFn read_fn);

// Mix additional entropy bytes into the CSPRNG state.
void prng_mix_entropy(const uint8_t* data, size_t len);

// Fill buffer with len cryptographically strong pseudo-random bytes.
// Returns 0 on success, -1 on invalid arguments.
int prng_fill_bytes(uint8_t* out, size_t len);

// Return NEVA_ENTROPY_STATUS_* flags.
uint32_t prng_entropy_status(void);

// Return the next pseudo-random 64-bit value.
uint64_t prng_next(void);

// Return a random value in [lo, hi) using rejection sampling.
uint64_t prng_range(uint64_t lo, uint64_t hi);

// Return a random value in [lo, hi) aligned to the given alignment.
// alignment must be a power of two.
uint64_t prng_range_aligned(uint64_t lo, uint64_t hi, uint64_t alignment);
