//
// ChaCha20 Fast-Key-Erasure CSPRNG for Neva OS
// Seeded from architectural counters and optional hardware entropy.
//

#include "prng.h"

#include <stddef.h>
#include <stdint.h>

#if !defined(NEVA_HOST_TEST)
#include "arch_cpu.h"
#include "spinlock.h"
#endif

// ============================================================================
// Internal State & Synchronization
// ============================================================================

#if defined(NEVA_HOST_TEST)
typedef struct {
    volatile uint32_t lock;
} PrngLock;
static inline void prng_lock_init(PrngLock* l) { l->lock = 0; }
static inline uint64_t prng_lock_acquire(PrngLock* l) {
    (void)l;
    return 0;
}
static inline void prng_lock_release(PrngLock* l, uint64_t flags) {
    (void)l;
    (void)flags;
}
#else
typedef SpinLock PrngLock;
static inline void prng_lock_init(PrngLock* l) { spinlock_init(l); }
static inline uint64_t prng_lock_acquire(PrngLock* l) {
    return spinlock_acquire_irqsave(l);
}
static inline void prng_lock_release(PrngLock* l, uint64_t flags) {
    spinlock_release(l);
    spinlock_irq_restore(flags);
}
#endif

static PrngLock g_prng_lock = { 0 };
static uint8_t g_key[32];
static uint64_t g_reseed_epoch = 0;
static uint64_t g_bytes_since_reseed = 0;
static uint32_t g_entropy_flags = 0;

static void secure_zero(volatile void* ptr, size_t len) {
    volatile uint8_t* p = (volatile uint8_t*)ptr;
    for (size_t i = 0; i < len; i++) p[i] = 0;
}

static uint64_t read_arch_counter(void) {
#if !defined(NEVA_HOST_TEST)
    return arch_counter_read();
#else
    return 0;
#endif
}

// ============================================================================
// RFC 8439 ChaCha20 Core
// ============================================================================

static inline uint32_t rotl32(uint32_t v, int c) {
    return (v << c) | (v >> (32 - c));
}

static inline uint32_t load_le32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void store_le32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
    p[2] = (uint8_t)((v >> 16) & 0xFFU);
    p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

static inline void chacha_qr(uint32_t* a, uint32_t* b,
                             uint32_t* c, uint32_t* d) {
    *a += *b; *d = rotl32(*d ^ *a, 16);
    *c += *d; *b = rotl32(*b ^ *c, 12);
    *a += *b; *d = rotl32(*d ^ *a, 8);
    *c += *d; *b = rotl32(*b ^ *c, 7);
}

static void chacha20_block(const uint8_t key[32], uint32_t counter,
                           const uint8_t nonce[12], uint8_t out[64]) {
    uint32_t state[16];
    uint32_t working[16];

    state[0] = 0x61707865U;
    state[1] = 0x3320646EU;
    state[2] = 0x79622D32U;
    state[3] = 0x6B206574U;
    for (int i = 0; i < 8; i++) {
        state[4 + i] = load_le32(key + i * 4);
    }
    state[12] = counter;
    for (int i = 0; i < 3; i++) {
        state[13 + i] = load_le32(nonce + i * 4);
    }

    for (int i = 0; i < 16; i++) working[i] = state[i];

    for (int round = 0; round < 10; round++) {
        chacha_qr(&working[0], &working[4], &working[8],  &working[12]);
        chacha_qr(&working[1], &working[5], &working[9],  &working[13]);
        chacha_qr(&working[2], &working[6], &working[10], &working[14]);
        chacha_qr(&working[3], &working[7], &working[11], &working[15]);
        chacha_qr(&working[0], &working[5], &working[10], &working[15]);
        chacha_qr(&working[1], &working[6], &working[11], &working[12]);
        chacha_qr(&working[2], &working[7], &working[8],  &working[13]);
        chacha_qr(&working[3], &working[4], &working[9],  &working[14]);
    }

    for (int i = 0; i < 16; i++) {
        store_le32(out + i * 4, working[i] + state[i]);
    }
    secure_zero(working, sizeof(working));
    secure_zero(state, sizeof(state));
}

static void build_nonce(uint64_t epoch, uint64_t extra, uint8_t nonce[12]) {
    store_le32(nonce + 0, (uint32_t)(epoch & 0xFFFFFFFFU));
    store_le32(nonce + 4, (uint32_t)(epoch >> 32));
    store_le32(nonce + 8, (uint32_t)(extra ^ (extra >> 32)));
}

static void mix_entropy_locked(const uint8_t* data, size_t len) {
    uint8_t nonce[12];
    uint8_t block[64];
    size_t offset = 0;

    if (len == 0) {
        g_reseed_epoch++;
        build_nonce(g_reseed_epoch, read_arch_counter(), nonce);
        chacha20_block(g_key, 0, nonce, block);
        for (size_t i = 0; i < 32; i++) g_key[i] = block[i];
    } else {
        while (offset < len) {
            size_t chunk = len - offset;
            if (chunk > 32U) chunk = 32U;
            for (size_t i = 0; i < chunk; i++) {
                g_key[i] ^= data[offset + i];
            }
            g_reseed_epoch++;
            build_nonce(g_reseed_epoch, read_arch_counter(), nonce);
            chacha20_block(g_key, 0, nonce, block);
            for (size_t i = 0; i < 32; i++) g_key[i] = block[i];
            offset += chunk;
        }
    }
    secure_zero(block, sizeof(block));
    secure_zero(nonce, sizeof(nonce));
}

// ============================================================================
// Hardware Entropy Hook
// ============================================================================

#define PRNG_HW_RESEED_INTERVAL 65536ULL

static PrngHwReadFn g_hw_rng_read = NULL;

int prng_attach_hw_rng(PrngHwReadFn read_fn) {
    if (!read_fn) return -1;
    uint8_t hw_seed[32];
    size_t got = read_fn(hw_seed, sizeof(hw_seed));
    if (got == 0) return -1;

    uint64_t flags = prng_lock_acquire(&g_prng_lock);
    mix_entropy_locked(hw_seed, got);
    g_hw_rng_read = read_fn;
    g_entropy_flags |= NEVA_ENTROPY_STATUS_READY | NEVA_ENTROPY_STATUS_HW_RNG;
    g_bytes_since_reseed = 0;
    prng_lock_release(&g_prng_lock, flags);
    secure_zero(hw_seed, sizeof(hw_seed));
    return 0;
}

// ============================================================================
// Public CSPRNG API
// ============================================================================

void prng_mix_entropy(const uint8_t* data, size_t len) {
    if (!data && len > 0) return;
    uint64_t flags = prng_lock_acquire(&g_prng_lock);
    mix_entropy_locked(data, len);
    g_entropy_flags |= NEVA_ENTROPY_STATUS_READY;
    prng_lock_release(&g_prng_lock, flags);
}

void prng_seed(uint64_t seed) {
    uint64_t material[4];
    material[0] = seed;
#if !defined(NEVA_HOST_TEST)
    material[1] = arch_counter_read();
    material[2] = arch_virtual_counter_read();
    material[3] = arch_cpu_read_id();
#else
    material[1] = seed ^ 0x9E3779B97F4A7C15ULL;
    material[2] = ~seed;
    material[3] = (seed << 17) | (seed >> 47);
#endif
    uint64_t flags = prng_lock_acquire(&g_prng_lock);
    mix_entropy_locked((const uint8_t*)material, sizeof(material));
    g_entropy_flags |= NEVA_ENTROPY_STATUS_READY;
    g_bytes_since_reseed = 0;
    prng_lock_release(&g_prng_lock, flags);
    secure_zero(material, sizeof(material));
}

int prng_fill_bytes(uint8_t* out, size_t len) {
    if (!out && len > 0) return -1;
    if (len == 0) return 0;

    uint64_t flags = prng_lock_acquire(&g_prng_lock);
    if (!(g_entropy_flags & NEVA_ENTROPY_STATUS_READY)) {
        uint64_t fallback = read_arch_counter() ^ 0xA5A55A5A12345678ULL;
        mix_entropy_locked((const uint8_t*)&fallback, sizeof(fallback));
        g_entropy_flags |= NEVA_ENTROPY_STATUS_READY;
    }

    PrngHwReadFn hw_fn = NULL;
    if (g_hw_rng_read && g_bytes_since_reseed >= PRNG_HW_RESEED_INTERVAL) {
        hw_fn = g_hw_rng_read;
    }
    if (hw_fn) {
        prng_lock_release(&g_prng_lock, flags);
        uint8_t hw_buf[32];
        size_t got = hw_fn(hw_buf, sizeof(hw_buf));
        flags = prng_lock_acquire(&g_prng_lock);
        if (got > 0) {
            mix_entropy_locked(hw_buf, got);
            g_bytes_since_reseed = 0;
        }
        secure_zero(hw_buf, sizeof(hw_buf));
    }

    // Fast-key-erasure: block 0 rotates g_key with bytes [0..31] and yields
    // the first 32 output bytes in [32..63]; subsequent blocks use req_key.
    uint8_t req_key[32];
    uint8_t nonce[12];
    uint8_t block[64];
    for (size_t i = 0; i < 32; i++) req_key[i] = g_key[i];

    g_reseed_epoch++;
    build_nonce(g_reseed_epoch, read_arch_counter(), nonce);
    chacha20_block(req_key, 0, nonce, block);
    for (size_t i = 0; i < 32; i++) g_key[i] = block[i];
    g_bytes_since_reseed += len;
    prng_lock_release(&g_prng_lock, flags);

    size_t written = 0;
    size_t first = len < 32U ? len : 32U;
    for (size_t i = 0; i < first; i++) out[i] = block[32U + i];
    written += first;

    uint32_t counter = 1;
    while (written < len) {
        chacha20_block(req_key, counter++, nonce, block);
        size_t chunk = len - written;
        if (chunk > 64U) chunk = 64U;
        for (size_t i = 0; i < chunk; i++) out[written + i] = block[i];
        written += chunk;
    }

    secure_zero(req_key, sizeof(req_key));
    secure_zero(nonce, sizeof(nonce));
    secure_zero(block, sizeof(block));
    return 0;
}

uint32_t prng_entropy_status(void) {
    uint64_t flags = prng_lock_acquire(&g_prng_lock);
    uint32_t status = g_entropy_flags;
    prng_lock_release(&g_prng_lock, flags);
    return status;
}

uint64_t prng_next(void) {
    uint64_t val = 0;
    (void)prng_fill_bytes((uint8_t*)&val, sizeof(val));
    return val;
}

static uint64_t prng_uniform(uint64_t range) {
    if (range <= 1ULL) return 0;
    uint64_t threshold = (0ULL - range) % range;
    for (;;) {
        uint64_t r = prng_next();
        if (r >= threshold) return r % range;
    }
}

uint64_t prng_range(uint64_t lo, uint64_t hi) {
    if (hi <= lo) return lo;
    return lo + prng_uniform(hi - lo);
}

uint64_t prng_range_aligned(uint64_t lo, uint64_t hi, uint64_t alignment) {
    if (alignment == 0ULL || (alignment & (alignment - 1ULL)) != 0ULL) {
        return lo;
    }
    if (lo > UINT64_MAX - (alignment - 1ULL)) return lo;
    lo = (lo + alignment - 1ULL) & ~(alignment - 1ULL);
    hi = hi & ~(alignment - 1ULL);
    if (hi <= lo) return lo;
    uint64_t slots = (hi - lo) / alignment;
    return lo + prng_uniform(slots) * alignment;
}
