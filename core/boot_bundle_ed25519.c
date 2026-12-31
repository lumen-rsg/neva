//
// Freestanding pure-C23 Ed25519 signature verifier for external BootBundles.
// Implements FIPS 180-4 SHA-512 and strict RFC 8032 Ed25519 verification:
//   - strict canonical S < L check
//   - strict canonical point decoding (y < p, canonical x == 0 sign bit)
//   - small-order (8-torsion) rejection for both public key A and R
//   - cofactorless verification [S]B - [k]A == R with constant-time ops
//   - zero dynamic allocation, zero floating point, zero __int128, zero asm
//

#include "boot_bundle_format.h"

#include <stddef.h>
#include <stdint.h>

// ============================================================================
// Constant-Time Helpers
// ============================================================================

static inline int64_t asr64(int64_t value, unsigned int shift) {
    uint64_t uval = (uint64_t)value;
    uint64_t sign = 0ULL - (uval >> 63);
    return (int64_t)((uval >> shift) | (sign << (64U - shift)));
}

static inline uint32_t ct_is_zero_u32(uint32_t value) {
    return (uint32_t)(((uint64_t)value - 1ULL) >> 63);
}

static int ct_bytes_equal(const uint8_t* left, const uint8_t* right,
                          size_t size) {
    uint32_t diff = 0U;
    for (size_t i = 0; i < size; i++) {
        diff |= (uint32_t)(left[i] ^ right[i]);
    }
    return (int)ct_is_zero_u32(diff);
}

static int ct_bytes_all_zero(const uint8_t* bytes, size_t size) {
    uint32_t acc = 0U;
    for (size_t i = 0; i < size; i++) {
        acc |= (uint32_t)bytes[i];
    }
    return (int)ct_is_zero_u32(acc);
}

// Constant-time unsigned 256-bit little-endian less-than: returns 1 if a < b.
static int ct_lt_256(const uint8_t a[32], const uint8_t b[32]) {
    uint32_t borrow = 0U;
    for (size_t i = 0; i < 32U; i++) {
        uint32_t diff = (uint32_t)a[i] - (uint32_t)b[i] - borrow;
        borrow = (diff >> 31) & 1U;
    }
    return (int)borrow;
}

// ============================================================================
// Freestanding FIPS 180-4 SHA-512
// ============================================================================

typedef struct {
    uint64_t state[8];
    uint64_t total_lo;
    uint64_t total_hi;
    uint8_t block[128];
} BootSha512;

static const uint64_t g_sha512_k[80] = {
    0x428a2f98d728ae22ULL, 0x7137449123ef65cdULL,
    0xb5c0fbcfec4d3b2fULL, 0xe9b5dba58189dbbcULL,
    0x3956c25bf348b538ULL, 0x59f111f1b605d019ULL,
    0x923f82a4af194f9bULL, 0xab1c5ed5da6d8118ULL,
    0xd807aa98a3030242ULL, 0x12835b0145706fbeULL,
    0x243185be4ee4b28cULL, 0x550c7dc3d5ffb4e2ULL,
    0x72be5d74f27b896fULL, 0x80deb1fe3b1696b1ULL,
    0x9bdc06a725c71235ULL, 0xc19bf174cf692694ULL,
    0xe49b69c19ef14ad2ULL, 0xefbe4786384f25e3ULL,
    0x0fc19dc68b8cd5b5ULL, 0x240ca1cc77ac9c65ULL,
    0x2de92c6f592b0275ULL, 0x4a7484aa6ea6e483ULL,
    0x5cb0a9dcbd41fbd4ULL, 0x76f988da831153b5ULL,
    0x983e5152ee66dfabULL, 0xa831c66d2db43210ULL,
    0xb00327c898fb213fULL, 0xbf597fc7beef0ee4ULL,
    0xc6e00bf33da88fc2ULL, 0xd5a79147930aa725ULL,
    0x06ca6351e003826fULL, 0x142929670a0e6e70ULL,
    0x27b70a8546d22ffcULL, 0x2e1b21385c26c926ULL,
    0x4d2c6dfc5ac42aedULL, 0x53380d139d95b3dfULL,
    0x650a73548baf63deULL, 0x766a0abb3c77b2a8ULL,
    0x81c2c92e47edaee6ULL, 0x92722c851482353bULL,
    0xa2bfe8a14cf10364ULL, 0xa81a664bbc423001ULL,
    0xc24b8b70d0f89791ULL, 0xc76c51a30654be30ULL,
    0xd192e819d6ef5218ULL, 0xd69906245565a910ULL,
    0xf40e35855771202aULL, 0x106aa07032bbd1b8ULL,
    0x19a4c116b8d2d0c8ULL, 0x1e376c085141ab53ULL,
    0x2748774cdf8eeb99ULL, 0x34b0bcb5e19b48a8ULL,
    0x391c0cb3c5c95a63ULL, 0x4ed8aa4ae3418acbULL,
    0x5b9cca4f7763e373ULL, 0x682e6ff3d6b2b8a3ULL,
    0x748f82ee5defb2fcULL, 0x78a5636f43172f60ULL,
    0x84c87814a1f0ab72ULL, 0x8cc702081a6439ecULL,
    0x90befffa23631e28ULL, 0xa4506cebde82bde9ULL,
    0xbef9a3f7b2c67915ULL, 0xc67178f2e372532bULL,
    0xca273eceea26619cULL, 0xd186b8c721c0c207ULL,
    0xeada7dd6cde0eb1eULL, 0xf57d4f7fee6ed178ULL,
    0x06f067aa72176fbaULL, 0x0a637dc5a2c898a6ULL,
    0x113f9804bef90daeULL, 0x1b710b35131c471bULL,
    0x28db77f523047d84ULL, 0x32caab7b40c72493ULL,
    0x3c9ebe0a15c9bebcULL, 0x431d67c49c100d4cULL,
    0x4cc5d4becb3e42b6ULL, 0x597f299cfc657e2aULL,
    0x5fcb6fab3ad6faecULL, 0x6c44198c4a475817ULL,
};

static inline uint64_t rotr64(uint64_t value, unsigned int amount) {
    return (value >> amount) | (value << (64U - amount));
}

static inline uint64_t load_be64(const uint8_t* bytes) {
    return ((uint64_t)bytes[0] << 56) | ((uint64_t)bytes[1] << 48)
        | ((uint64_t)bytes[2] << 40) | ((uint64_t)bytes[3] << 32)
        | ((uint64_t)bytes[4] << 24) | ((uint64_t)bytes[5] << 16)
        | ((uint64_t)bytes[6] << 8) | (uint64_t)bytes[7];
}

static inline void store_be64(uint8_t* out, uint64_t value) {
    out[0] = (uint8_t)(value >> 56);
    out[1] = (uint8_t)(value >> 48);
    out[2] = (uint8_t)(value >> 40);
    out[3] = (uint8_t)(value >> 32);
    out[4] = (uint8_t)(value >> 24);
    out[5] = (uint8_t)(value >> 16);
    out[6] = (uint8_t)(value >> 8);
    out[7] = (uint8_t)value;
}

static void sha512_transform(BootSha512* ctx, const uint8_t block[128]) {
    uint64_t w[16];
    for (size_t i = 0; i < 16U; i++) {
        w[i] = load_be64(block + i * 8U);
    }

    uint64_t a = ctx->state[0];
    uint64_t b = ctx->state[1];
    uint64_t c = ctx->state[2];
    uint64_t d = ctx->state[3];
    uint64_t e = ctx->state[4];
    uint64_t f = ctx->state[5];
    uint64_t g = ctx->state[6];
    uint64_t h = ctx->state[7];

    for (size_t round = 0; round < 80U; round++) {
        uint64_t word;
        if (round < 16U) {
            word = w[round];
        } else {
            uint64_t w15 = w[(round - 15U) & 15U];
            uint64_t w2 = w[(round - 2U) & 15U];
            uint64_t s0 = rotr64(w15, 1U) ^ rotr64(w15, 8U) ^ (w15 >> 7);
            uint64_t s1 = rotr64(w2, 19U) ^ rotr64(w2, 61U) ^ (w2 >> 6);
            word = w[round & 15U] + s0 + w[(round - 7U) & 15U] + s1;
            w[round & 15U] = word;
        }
        uint64_t big_s1 = rotr64(e, 14U) ^ rotr64(e, 18U) ^ rotr64(e, 41U);
        uint64_t ch = (g ^ (e & (f ^ g)));
        uint64_t t1 = h + big_s1 + ch + g_sha512_k[round] + word;
        uint64_t big_s0 = rotr64(a, 28U) ^ rotr64(a, 34U) ^ rotr64(a, 39U);
        uint64_t maj = (a & b) | (c & (a | b));
        uint64_t t2 = big_s0 + maj;

        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }

    ctx->state[0] += a;
    ctx->state[1] += b;
    ctx->state[2] += c;
    ctx->state[3] += d;
    ctx->state[4] += e;
    ctx->state[5] += f;
    ctx->state[6] += g;
    ctx->state[7] += h;
}

static void sha512_init(BootSha512* ctx) {
    ctx->state[0] = 0x6a09e667f3bcc908ULL;
    ctx->state[1] = 0xbb67ae8584caa73bULL;
    ctx->state[2] = 0x3c6ef372fe94f82bULL;
    ctx->state[3] = 0xa54ff53a5f1d36f1ULL;
    ctx->state[4] = 0x510e527fade682d1ULL;
    ctx->state[5] = 0x9b05688c2b3e6c1fULL;
    ctx->state[6] = 0x1f83d9abfb41bd6bULL;
    ctx->state[7] = 0x5be0cd19137e2179ULL;
    ctx->total_lo = 0ULL;
    ctx->total_hi = 0ULL;
}

static void sha512_update(BootSha512* ctx, const uint8_t* data, size_t size) {
    if (size == 0U) return;
    size_t offset = (size_t)(ctx->total_lo & 127ULL);
    uint64_t next_lo = ctx->total_lo + (uint64_t)size;
    if (next_lo < ctx->total_lo) ctx->total_hi++;
    ctx->total_lo = next_lo;

    size_t remaining = size;
    if (offset != 0U) {
        size_t take = 128U - offset;
        if (take > remaining) take = remaining;
        for (size_t i = 0; i < take; i++) {
            ctx->block[offset + i] = data[i];
        }
        data += take;
        remaining -= take;
        if (offset + take == 128U) {
            sha512_transform(ctx, ctx->block);
        }
    }
    while (remaining >= 128U) {
        sha512_transform(ctx, data);
        data += 128U;
        remaining -= 128U;
    }
    for (size_t i = 0; i < remaining; i++) {
        ctx->block[i] = data[i];
    }
}

static void sha512_final(BootSha512* ctx, uint8_t digest[64]) {
    uint64_t bits_lo = ctx->total_lo << 3;
    uint64_t bits_hi = (ctx->total_hi << 3) | (ctx->total_lo >> 61);
    size_t offset = (size_t)(ctx->total_lo & 127ULL);

    ctx->block[offset++] = 0x80U;
    if (offset > 112U) {
        while (offset < 128U) ctx->block[offset++] = 0U;
        sha512_transform(ctx, ctx->block);
        offset = 0U;
    }
    while (offset < 112U) ctx->block[offset++] = 0U;
    store_be64(ctx->block + 112U, bits_hi);
    store_be64(ctx->block + 120U, bits_lo);
    sha512_transform(ctx, ctx->block);

    for (size_t i = 0; i < 8U; i++) {
        store_be64(digest + i * 8U, ctx->state[i]);
    }
}

// ============================================================================
// Field Arithmetic mod p = 2^255 - 19 (16 limbs, radix 2^16)
// ============================================================================

typedef int64_t Fe[16];

// p = 2^255 - 19 in little-endian bytes.
static const uint8_t g_ed25519_p_bytes[32] = {
    0xedU, 0xffU, 0xffU, 0xffU, 0xffU, 0xffU, 0xffU, 0xffU,
    0xffU, 0xffU, 0xffU, 0xffU, 0xffU, 0xffU, 0xffU, 0xffU,
    0xffU, 0xffU, 0xffU, 0xffU, 0xffU, 0xffU, 0xffU, 0xffU,
    0xffU, 0xffU, 0xffU, 0xffU, 0xffU, 0xffU, 0xffU, 0x7fU,
};

// Group order L = 2^252 + 27742317777372353535851937790883648493 (little-endian).
static const uint8_t g_ed25519_l[32] = {
    0xedU, 0xd3U, 0xf5U, 0x5cU, 0x1aU, 0x63U, 0x12U, 0x58U,
    0xd6U, 0x9cU, 0xf7U, 0xa2U, 0xdeU, 0xf9U, 0xdeU, 0x14U,
    0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U,
    0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x10U,
};

// Curve constant d = -121665 / 121666 mod p.
static const Fe g_fe_d = {
    30883, 4953, 19914, 30187, 55467, 16705, 2637, 112,
    59544, 30585, 16505, 36039, 65139, 11119, 27886, 20995,
};

// 2 * d mod p.
static const Fe g_fe_d2 = {
    61785, 9906, 39828, 60374, 45398, 33411, 5274, 224,
    53552, 61171, 33010, 6542, 64743, 22239, 55772, 9222,
};

// sqrt(-1) = 2^((p - 1) / 4) mod p.
static const Fe g_fe_sqrtm1 = {
    41136, 18958, 6951, 50414, 58488, 44335, 6150, 12099,
    55207, 15867, 153, 11085, 57099, 20417, 9344, 11139,
};

// Base point B = (Bx, By, 1, Bx * By mod p).
static const Fe g_base_x = {
    54554, 36645, 11616, 51542, 42930, 38181, 51040, 26924,
    56412, 64982, 57905, 49316, 21502, 52590, 14035, 8553,
};

static const Fe g_base_y = {
    26200, 26214, 26214, 26214, 26214, 26214, 26214, 26214,
    26214, 26214, 26214, 26214, 26214, 26214, 26214, 26214,
};

static const Fe g_base_t = {
    56739, 42423, 35507, 28126, 21237, 30545, 40832, 8432,
    58237, 25771, 20110, 26346, 30309, 55179, 24335, 26503,
};

static void fe_zero(Fe out) {
    for (size_t i = 0; i < 16U; i++) out[i] = 0;
}

static void fe_one(Fe out) {
    out[0] = 1;
    for (size_t i = 1; i < 16U; i++) out[i] = 0;
}

static void fe_copy(Fe out, const Fe in) {
    for (size_t i = 0; i < 16U; i++) out[i] = in[i];
}

static void fe_cmov(Fe out, const Fe in, uint32_t cond) {
    uint64_t mask = 0ULL - (uint64_t)(cond & 1U);
    for (size_t i = 0; i < 16U; i++) {
        uint64_t a = (uint64_t)out[i];
        uint64_t b = (uint64_t)in[i];
        out[i] = (int64_t)(a ^ (mask & (a ^ b)));
    }
}

static void fe_add(Fe out, const Fe a, const Fe b) {
    for (size_t i = 0; i < 16U; i++) out[i] = a[i] + b[i];
}

static void fe_sub(Fe out, const Fe a, const Fe b) {
    for (size_t i = 0; i < 16U; i++) out[i] = a[i] - b[i];
}

static void fe_neg(Fe out, const Fe a) {
    for (size_t i = 0; i < 16U; i++) out[i] = -a[i];
}

static void fe_carry(Fe o) {
    for (size_t i = 0; i < 15U; i++) {
        int64_t carry = asr64(o[i], 16);
        o[i] = (int64_t)((uint64_t)o[i] & 0xFFFFULL);
        o[i + 1U] += carry;
    }
    int64_t top_carry = asr64(o[15], 16);
    o[15] = (int64_t)((uint64_t)o[15] & 0xFFFFULL);
    o[0] += 38 * top_carry;
}

static void fe_mul(Fe out, const Fe a, const Fe b) {
    int64_t t[31];
    for (size_t i = 0; i < 31U; i++) t[i] = 0;
    for (size_t i = 0; i < 16U; i++) {
        for (size_t j = 0; j < 16U; j++) {
            t[i + j] += a[i] * b[j];
        }
    }
    for (size_t i = 0; i < 15U; i++) {
        t[i] += 38 * t[i + 16U];
    }
    for (size_t i = 0; i < 16U; i++) {
        out[i] = t[i];
    }
    fe_carry(out);
    fe_carry(out);
}

static void fe_sq(Fe out, const Fe a) {
    fe_mul(out, a, a);
}

// Canonical reduction mod p = 2^255 - 19 into unique bytes in [0, p - 1].
static void fe_tobytes(uint8_t out[32], const Fe n) {
    Fe t;
    fe_copy(t, n);
    fe_carry(t);
    fe_carry(t);

    // After two carries, t[1..15] in [0, 65535] and t[0] in [-38, 65573],
    // so V in [-38, 2p + 75]. Adding p = 2^255 - 19 lifts V + p into
    // [p - 38, 3p + 75] subset [0, 4p) without wrap-around.
    t[0] -= 19;
    t[15] += 32768;
    for (size_t i = 0; i < 15U; i++) {
        int64_t carry = asr64(t[i], 16);
        t[i] = (int64_t)((uint64_t)t[i] & 0xFFFFULL);
        t[i + 1U] += carry;
    }

    // Three constant-time conditional subtractions of p reduce [0, 4p) to [0, p).
    for (int pass = 0; pass < 3; pass++) {
        Fe m;
        int64_t borrow = 0;
        for (size_t i = 0; i < 16U; i++) {
            int64_t p_limb = (i == 0U) ? 0xFFED : (i == 15U ? 0x7FFF : 0xFFFF);
            int64_t diff = t[i] - p_limb - borrow;
            m[i] = (int64_t)((uint64_t)diff & 0xFFFFULL);
            borrow = (int64_t)(((uint64_t)diff >> 63) & 1ULL);
        }
        // Keep m when borrow == 0 (i.e. t >= p).
        fe_cmov(t, m, (uint32_t)(1 - borrow));
    }

    for (size_t i = 0; i < 16U; i++) {
        out[2U * i] = (uint8_t)((uint64_t)t[i] & 0xFFULL);
        out[2U * i + 1U] = (uint8_t)(((uint64_t)t[i] >> 8) & 0xFFULL);
    }
}

static void fe_frombytes_masked(Fe out, const uint8_t bytes[32]) {
    for (size_t i = 0; i < 16U; i++) {
        out[i] = (int64_t)((uint32_t)bytes[2U * i]
                           | ((uint32_t)bytes[2U * i + 1U] << 8));
    }
    out[15] &= 0x7FFF;
}

static uint32_t fe_is_zero(const Fe f) {
    uint8_t bytes[32];
    fe_tobytes(bytes, f);
    return (uint32_t)ct_bytes_all_zero(bytes, sizeof(bytes));
}

static uint32_t fe_equal(const Fe a, const Fe b) {
    Fe diff;
    fe_sub(diff, a, b);
    return fe_is_zero(diff);
}

// Compute z^(p - 2) = z^(2^255 - 21) mod p.
static void fe_invert(Fe out, const Fe z) {
    Fe t;
    fe_copy(t, z);
    for (int i = 253; i >= 0; i--) {
        fe_sq(t, t);
        if (i != 4 && i != 2) {
            fe_mul(t, t, z);
        }
    }
    fe_copy(out, t);
}

// Compute z^((p - 5) / 8) = z^(2^252 - 3) mod p.
static void fe_pow22523(Fe out, const Fe z) {
    Fe t;
    fe_copy(t, z);
    for (int i = 250; i >= 0; i--) {
        fe_sq(t, t);
        if (i != 1) {
            fe_mul(t, t, z);
        }
    }
    fe_copy(out, t);
}

// ============================================================================
// Extended Twisted Edwards Group Operations (X : Y : Z : T)
// ============================================================================

typedef struct {
    Fe x;
    Fe y;
    Fe z;
    Fe t;
} GeP3;

static void ge_identity(GeP3* p) {
    fe_zero(p->x);
    fe_one(p->y);
    fe_one(p->z);
    fe_zero(p->t);
}

static void ge_basepoint(GeP3* p) {
    fe_copy(p->x, g_base_x);
    fe_copy(p->y, g_base_y);
    fe_one(p->z);
    fe_copy(p->t, g_base_t);
}

static void ge_neg(GeP3* out, const GeP3* in) {
    fe_neg(out->x, in->x);
    fe_copy(out->y, in->y);
    fe_copy(out->z, in->z);
    fe_neg(out->t, in->t);
}

// Unified complete twisted Edwards addition (Hisil-Wong-Carter-Dawson 2008).
// Valid for all points on Ed25519 including P == Q, identity, and inverses.
static void ge_add(GeP3* out, const GeP3* p, const GeP3* q) {
    Fe a, b, c, d, e, f, g, h, t0, t1;

    fe_sub(t0, p->y, p->x);
    fe_sub(t1, q->y, q->x);
    fe_mul(a, t0, t1);

    fe_add(t0, p->y, p->x);
    fe_add(t1, q->y, q->x);
    fe_mul(b, t0, t1);

    fe_mul(t0, p->t, q->t);
    fe_mul(c, t0, g_fe_d2);

    fe_mul(t0, p->z, q->z);
    fe_add(d, t0, t0);

    fe_sub(e, b, a);
    fe_sub(f, d, c);
    fe_add(g, d, c);
    fe_add(h, b, a);

    fe_mul(out->x, e, f);
    fe_mul(out->y, g, h);
    fe_mul(out->z, f, g);
    fe_mul(out->t, e, h);
}

static void ge_cmov(GeP3* out, const GeP3* in, uint32_t cond) {
    fe_cmov(out->x, in->x, cond);
    fe_cmov(out->y, in->y, cond);
    fe_cmov(out->z, in->z, cond);
    fe_cmov(out->t, in->t, cond);
}

static void ge_select4(GeP3* out, const GeP3 table[4], uint32_t index) {
    ge_identity(out);
    for (uint32_t i = 0; i < 4U; i++) {
        uint32_t eq = ct_is_zero_u32(index ^ i);
        ge_cmov(out, &table[i], eq);
    }
}

static void ge_tobytes(uint8_t out[32], const GeP3* p) {
    Fe recip, x, y;
    uint8_t x_bytes[32];
    fe_invert(recip, p->z);
    fe_mul(x, p->x, recip);
    fe_mul(y, p->y, recip);
    fe_tobytes(out, y);
    fe_tobytes(x_bytes, x);
    out[31] |= (uint8_t)((x_bytes[0] & 1U) << 7);
}

// Returns 1 if 8 * p == identity (i.e. p is an 8-torsion small-order point).
static int ge_is_small_order(const GeP3* p) {
    GeP3 acc;
    ge_add(&acc, p, p);      // 2P
    ge_add(&acc, &acc, &acc); // 4P
    ge_add(&acc, &acc, &acc); // 8P
    return (int)(fe_is_zero(acc.x) & fe_equal(acc.y, acc.z));
}

// Strict RFC 8032 point decoding:
//   - rejects non-canonical y >= p
//   - rejects points not on the curve
//   - rejects non-canonical x == 0 with sign bit == 1
//   - rejects small-order (8-torsion) points
static int ge_frombytes_strict(GeP3* out, const uint8_t enc[32]) {
    uint8_t y_canonical[32];
    for (size_t i = 0; i < 32U; i++) y_canonical[i] = enc[i];
    uint32_t x_sign = (uint32_t)((enc[31] >> 7) & 1U);
    y_canonical[31] &= 0x7FU;

    if (!ct_lt_256(y_canonical, g_ed25519_p_bytes)) {
        return 0;
    }

    Fe y, y2, u, v, v2, v3, v4, v7, uv3, uv7, x, vx2, chk_pos, chk_neg, x_i, neg_x;
    fe_frombytes_masked(y, enc);
    fe_sq(y2, y);

    Fe one;
    fe_one(one);
    fe_sub(u, y2, one);            // u = y^2 - 1
    fe_mul(v, y2, g_fe_d);
    fe_add(v, v, one);             // v = d * y^2 + 1

    fe_sq(v2, v);
    fe_mul(v3, v2, v);
    fe_sq(v4, v2);
    fe_mul(v7, v4, v3);
    fe_mul(uv3, u, v3);
    fe_mul(uv7, u, v7);

    fe_pow22523(x, uv7);
    fe_mul(x, x, uv3);             // x = u*v^3 * (u*v^7)^((p-5)/8)

    fe_sq(vx2, x);
    fe_mul(vx2, vx2, v);
    fe_sub(chk_pos, vx2, u);
    fe_add(chk_neg, vx2, u);

    uint32_t is_pos = fe_is_zero(chk_pos);
    uint32_t is_neg = fe_is_zero(chk_neg);
    if (!(is_pos | is_neg)) {
        return 0;
    }

    fe_mul(x_i, x, g_fe_sqrtm1);
    fe_cmov(x, x_i, is_neg & (1U - is_pos));

    uint32_t x_is_zero = fe_is_zero(x);
    if (x_is_zero && x_sign) {
        return 0;
    }

    uint8_t x_bytes[32];
    fe_tobytes(x_bytes, x);
    uint32_t flip = ((uint32_t)(x_bytes[0] & 1U)) ^ x_sign;
    fe_neg(neg_x, x);
    fe_cmov(x, neg_x, flip);

    fe_copy(out->x, x);
    fe_copy(out->y, y);
    fe_one(out->z);
    fe_mul(out->t, x, y);

    if (ge_is_small_order(out)) {
        return 0;
    }
    return 1;
}

// Constant-time simultaneous scalar multiplication: out = [s]B + [k]neg_a.
static void ge_double_scalarmult(GeP3* out, const uint8_t s[32],
                                 const uint8_t k[32], const GeP3* neg_a) {
    GeP3 table[4];
    ge_identity(&table[0]);
    ge_basepoint(&table[1]);
    table[2] = *neg_a;
    ge_add(&table[3], &table[1], &table[2]);

    GeP3 acc;
    GeP3 term;
    ge_identity(&acc);
    for (int bit = 255; bit >= 0; bit--) {
        ge_add(&acc, &acc, &acc);
        size_t byte_idx = (size_t)bit >> 3;
        unsigned int bit_shift = (unsigned int)(bit & 7);
        uint32_t sb = (uint32_t)((s[byte_idx] >> bit_shift) & 1U);
        uint32_t kb = (uint32_t)((k[byte_idx] >> bit_shift) & 1U);
        ge_select4(&term, table, sb | (kb << 1));
        ge_add(&acc, &acc, &term);
    }
    *out = acc;
}

// Reduce a 512-bit little-endian integer modulo L into 32 canonical bytes.
static void scalar_reduce_mod_l(uint8_t out[32], const uint8_t hash[64]) {
    int64_t x[64];
    for (size_t i = 0; i < 64U; i++) {
        x[i] = (int64_t)hash[i];
    }
    for (int i = 63; i >= 32; i--) {
        int64_t carry = 0;
        for (int j = i - 32; j < i - 12; j++) {
            x[j] += carry - 16 * x[i] * (int64_t)g_ed25519_l[j - (i - 32)];
            carry = asr64(x[j] + 128, 8);
            x[j] -= carry * 256;
        }
        x[i - 12] += carry;
        x[i] = 0;
    }
    int64_t carry = 0;
    int64_t q = asr64(x[31], 4);
    for (size_t j = 0; j < 32U; j++) {
        x[j] += carry - q * (int64_t)g_ed25519_l[j];
        carry = asr64(x[j], 8);
        x[j] = (int64_t)((uint64_t)x[j] & 255ULL);
    }
    for (size_t j = 0; j < 32U; j++) {
        x[j] -= carry * (int64_t)g_ed25519_l[j];
    }
    for (size_t i = 0; i < 32U; i++) {
        if (i + 1U < 32U) {
            x[i + 1U] += asr64(x[i], 8);
        }
        out[i] = (uint8_t)((uint64_t)x[i] & 255ULL);
    }
}

// ============================================================================
// Public Ed25519 Verification & BootBundle Key-Store Callback
// ============================================================================

void boot_bundle_ed25519_key_id(
    const uint8_t public_key[NEVA_BOOT_ED25519_PUBLIC_KEY_SIZE],
    uint8_t key_id[NEVA_BOOT_KEY_ID_SIZE]) {
    boot_bundle_sha256(public_key, NEVA_BOOT_ED25519_PUBLIC_KEY_SIZE, key_id);
}

int boot_bundle_ed25519_verify(
    const uint8_t public_key[NEVA_BOOT_ED25519_PUBLIC_KEY_SIZE],
    const uint8_t* message, size_t message_length,
    const uint8_t signature[NEVA_BOOT_ED25519_SIGNATURE_SIZE]) {
    if (!public_key || !signature || (message_length > 0U && !message)) {
        return 0;
    }

    const uint8_t* sig_r = signature;
    const uint8_t* sig_s = signature + 32U;

    // 1. Strict canonical scalar check: 0 <= S < L.
    if (!ct_lt_256(sig_s, g_ed25519_l)) {
        return 0;
    }

    // 2. Strict canonical & non-small-order decoding of public key A and R.
    GeP3 point_a;
    GeP3 point_r;
    if (!ge_frombytes_strict(&point_a, public_key)
        || !ge_frombytes_strict(&point_r, sig_r)) {
        return 0;
    }

    // 3. Compute k = SHA-512(R || A || M) mod L.
    BootSha512 sha;
    uint8_t hash[64];
    uint8_t k_scalar[32];
    sha512_init(&sha);
    sha512_update(&sha, sig_r, 32U);
    sha512_update(&sha, public_key, 32U);
    if (message_length > 0U) {
        sha512_update(&sha, message, message_length);
    }
    sha512_final(&sha, hash);
    scalar_reduce_mod_l(k_scalar, hash);

    // 4. Cofactorless check: [S]B - [k]A == R.
    GeP3 neg_a;
    GeP3 computed_r;
    uint8_t computed_r_bytes[32];
    ge_neg(&neg_a, &point_a);
    ge_double_scalarmult(&computed_r, sig_s, k_scalar, &neg_a);
    ge_tobytes(computed_r_bytes, &computed_r);

    return ct_bytes_equal(computed_r_bytes, sig_r, 32U);
}

__attribute__((used))
int boot_bundle_verify_ed25519(
    void* context, const uint8_t key_id[NEVA_BOOT_KEY_ID_SIZE],
    const uint8_t descriptor_sha256[32],
    const uint8_t signature[NEVA_BOOT_ED25519_SIGNATURE_SIZE]) {
    if (!context || !key_id || !descriptor_sha256 || !signature) {
        return 0;
    }
    const NevaBootKeyStore* store = (const NevaBootKeyStore*)context;
    if (!store->keys || store->key_count == 0U) {
        return 0;
    }
    if (ct_bytes_all_zero(key_id, NEVA_BOOT_KEY_ID_SIZE)) {
        return 0;
    }

    uint8_t matched_pubkey[NEVA_BOOT_ED25519_PUBLIC_KEY_SIZE];
    for (size_t i = 0; i < sizeof(matched_pubkey); i++) {
        matched_pubkey[i] = 0U;
    }
    size_t id_match_count = 0U;
    size_t active_match_count = 0U;
    uint32_t revoked_seen = 0U;

    for (size_t index = 0; index < store->key_count; index++) {
        const NevaBootTrustedKey* entry = &store->keys[index];
        uint32_t id_match = (uint32_t)ct_bytes_equal(
            entry->key_id, key_id, NEVA_BOOT_KEY_ID_SIZE);
        uint32_t active_only = ct_is_zero_u32(
            entry->flags ^ NEVA_BOOT_TRUSTED_KEY_ACTIVE);
        uint32_t is_revoked = 1U - ct_is_zero_u32(
            entry->flags & NEVA_BOOT_TRUSTED_KEY_REVOKED);
        uint32_t select = id_match & active_only;
        uint8_t byte_mask = (uint8_t)(0U - select);
        for (size_t b = 0; b < sizeof(matched_pubkey); b++) {
            matched_pubkey[b] |= (uint8_t)(entry->public_key[b] & byte_mask);
        }
        id_match_count += (size_t)id_match;
        active_match_count += (size_t)select;
        revoked_seen |= id_match & is_revoked;
    }

    // Fail closed if key_id is absent, duplicated across any flag state, or
    // marked revoked by any entry in the key store.
    if (id_match_count != 1U || active_match_count != 1U || revoked_seen != 0U) {
        return 0;
    }

    // Bind key_id to SHA-256(public_key) per item-b-boot-bundle-abi.md.
    uint8_t computed_key_id[NEVA_BOOT_KEY_ID_SIZE];
    boot_bundle_ed25519_key_id(matched_pubkey, computed_key_id);
    if (!ct_bytes_equal(computed_key_id, key_id, NEVA_BOOT_KEY_ID_SIZE)) {
        return 0;
    }

    return boot_bundle_ed25519_verify(
        matched_pubkey, descriptor_sha256, 32U, signature);
}
