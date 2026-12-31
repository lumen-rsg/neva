//
// apps/libc/crypto.c — SHA-256, HMAC-SHA256, and PBKDF2-SHA256 helpers
//

#include "libneva.h"

static const uint32_t sha256_k[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5,
    0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
    0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
    0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7,
    0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
    0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3,
    0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5,
    0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

#define SHA256_ROTR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))
#define SHA256_CH(x, y, z)  (((x) & (y)) ^ (~(x) & (z)))
#define SHA256_MAJ(x, y, z) (((x) & (y)) ^ ((x) & (z)) ^ ((y) & (z)))
#define SHA256_SIGMA0(x) (SHA256_ROTR(x, 2) ^ SHA256_ROTR(x, 13) ^ SHA256_ROTR(x, 22))
#define SHA256_SIGMA1(x) (SHA256_ROTR(x, 6) ^ SHA256_ROTR(x, 11) ^ SHA256_ROTR(x, 25))
#define SHA256_sigma0(x) (SHA256_ROTR(x, 7) ^ SHA256_ROTR(x, 18) ^ ((x) >> 3))
#define SHA256_sigma1(x) (SHA256_ROTR(x, 17) ^ SHA256_ROTR(x, 19) ^ ((x) >> 10))

#define SHA256_ROUND(a, b, c, d, e, f, g, h, idx, wv) do { \
    uint32_t t1_ = (h) + SHA256_SIGMA1(e) + SHA256_CH(e, f, g) \
        + sha256_k[(idx)] + (wv); \
    uint32_t t2_ = SHA256_SIGMA0(a) + SHA256_MAJ(a, b, c); \
    (d) += t1_; \
    (h) = t1_ + t2_; \
} while (0)

static void sha256_transform_words(uint32_t state[8], const uint32_t in[16]) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++) {
        w[i] = in[i];
    }
    for (int i = 16; i < 64; i++) {
        w[i] = SHA256_sigma1(w[i - 2]) + w[i - 7]
            + SHA256_sigma0(w[i - 15]) + w[i - 16];
    }

    uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
    uint32_t e = state[4], f = state[5], g = state[6], h = state[7];

    for (int i = 0; i < 64; i += 8) {
        SHA256_ROUND(a, b, c, d, e, f, g, h, i + 0, w[i + 0]);
        SHA256_ROUND(h, a, b, c, d, e, f, g, i + 1, w[i + 1]);
        SHA256_ROUND(g, h, a, b, c, d, e, f, i + 2, w[i + 2]);
        SHA256_ROUND(f, g, h, a, b, c, d, e, i + 3, w[i + 3]);
        SHA256_ROUND(e, f, g, h, a, b, c, d, i + 4, w[i + 4]);
        SHA256_ROUND(d, e, f, g, h, a, b, c, i + 5, w[i + 5]);
        SHA256_ROUND(c, d, e, f, g, h, a, b, i + 6, w[i + 6]);
        SHA256_ROUND(b, c, d, e, f, g, h, a, i + 7, w[i + 7]);
    }

    state[0] += a; state[1] += b; state[2] += c; state[3] += d;
    state[4] += e; state[5] += f; state[6] += g; state[7] += h;
}

static void sha256_transform(Sha256Ctx* ctx, const uint8_t block[64]) {
    uint32_t words[16];
    for (int i = 0; i < 16; i++) {
        words[i] = ((uint32_t)block[i * 4] << 24)
                 | ((uint32_t)block[i * 4 + 1] << 16)
                 | ((uint32_t)block[i * 4 + 2] << 8)
                 | (uint32_t)block[i * 4 + 3];
    }
    sha256_transform_words(ctx->state, words);
}

void sha256_init(Sha256Ctx* ctx) {
    ctx->state[0] = 0x6a09e667; ctx->state[1] = 0xbb67ae85;
    ctx->state[2] = 0x3c6ef372; ctx->state[3] = 0xa54ff53a;
    ctx->state[4] = 0x510e527f; ctx->state[5] = 0x9b05688c;
    ctx->state[6] = 0x1f83d9ab; ctx->state[7] = 0x5be0cd19;
    ctx->count = 0;
}

void sha256_update(Sha256Ctx* ctx, const uint8_t* data, size_t len) {
    size_t idx = (size_t)(ctx->count & 63U);
    ctx->count += len;

    size_t offset = 0;
    if (idx != 0U && idx + len >= 64U) {
        size_t fill = 64U - idx;
        memcpy(ctx->buffer + idx, data, fill);
        sha256_transform(ctx, ctx->buffer);
        offset = fill;
        idx = 0U;
    }
    while (offset + 64U <= len) {
        sha256_transform(ctx, data + offset);
        offset += 64U;
    }
    if (offset < len) {
        memcpy(ctx->buffer + idx, data + offset, len - offset);
    }
}

void sha256_final(Sha256Ctx* ctx, uint8_t hash[32]) {
    uint64_t bits = ctx->count * 8;
    size_t idx = (size_t)(ctx->count & 63U);

    ctx->buffer[idx++] = 0x80;
    if (idx > 56) {
        memset(ctx->buffer + idx, 0, 64U - idx);
        sha256_transform(ctx, ctx->buffer);
        idx = 0;
    }
    memset(ctx->buffer + idx, 0, 56U - idx);

    // Append length in big-endian
    for (int i = 7; i >= 0; i--) {
        ctx->buffer[56 + (7 - i)] = (uint8_t)(bits >> (i * 8));
    }
    sha256_transform(ctx, ctx->buffer);

    for (int i = 0; i < 8; i++) {
        hash[i * 4]     = (uint8_t)(ctx->state[i] >> 24);
        hash[i * 4 + 1] = (uint8_t)(ctx->state[i] >> 16);
        hash[i * 4 + 2] = (uint8_t)(ctx->state[i] >> 8);
        hash[i * 4 + 3] = (uint8_t)(ctx->state[i]);
    }
}

void sha256(const uint8_t* data, size_t len, uint8_t hash[32]) {
    Sha256Ctx ctx;
    sha256_init(&ctx);
    sha256_update(&ctx, data, len);
    sha256_final(&ctx, hash);
}

void neva_secure_clear(void* data, size_t size) {
    volatile uint8_t* bytes = (volatile uint8_t*)data;
    while (size-- > 0) *bytes++ = 0;
}

int neva_constant_time_equal(const uint8_t* lhs, const uint8_t* rhs,
                             size_t size) {
    if (!lhs || !rhs) return 0;
    uint8_t difference = 0;
    for (size_t i = 0; i < size; i++) difference |= lhs[i] ^ rhs[i];
    return difference == 0;
}

int neva_pbkdf2_sha256(const uint8_t* password, size_t password_len,
                       const uint8_t* salt, size_t salt_len,
                       uint32_t iterations, uint8_t output[32]) {
    if (!password || !salt || !output || salt_len > 32 || iterations == 0) {
        return -1;
    }

    // Derive HMAC key block once and cache the SHA-256 midstates after the
    // 64-byte ipad and opad blocks. This cuts per-iteration SHA-256
    // compressions in half (2 instead of 4) and eliminates per-round padding
    // and endian serialization overhead.
    uint8_t key_block[64] = { 0 };
    if (password_len > sizeof(key_block)) {
        sha256(password, password_len, key_block);
    } else if (password_len > 0) {
        memcpy(key_block, password, password_len);
    }

    uint8_t pad_block[64];
    Sha256Ctx mid;
    uint32_t ipad_state[8];
    uint32_t opad_state[8];

    for (size_t i = 0; i < sizeof(pad_block); i++) {
        pad_block[i] = key_block[i] ^ 0x36U;
    }
    sha256_init(&mid);
    sha256_transform(&mid, pad_block);
    for (int i = 0; i < 8; i++) ipad_state[i] = mid.state[i];

    for (size_t i = 0; i < sizeof(pad_block); i++) {
        pad_block[i] = key_block[i] ^ 0x5CU;
    }
    sha256_init(&mid);
    sha256_transform(&mid, pad_block);
    for (int i = 0; i < 8; i++) opad_state[i] = mid.state[i];

    neva_secure_clear(key_block, sizeof(key_block));
    neva_secure_clear(pad_block, sizeof(pad_block));

    // Round 1 inner block: salt (<=32 B) || BE32(1) || 0x80 || zeros || bitlen.
    uint8_t first_block[64] = { 0 };
    if (salt_len > 0) memcpy(first_block, salt, salt_len);
    first_block[salt_len + 3U] = 1U;
    first_block[salt_len + 4U] = 0x80U;
    uint32_t first_bits = (uint32_t)((64U + salt_len + 4U) * 8U);
    first_block[60] = (uint8_t)(first_bits >> 24);
    first_block[61] = (uint8_t)(first_bits >> 16);
    first_block[62] = (uint8_t)(first_bits >> 8);
    first_block[63] = (uint8_t)(first_bits);

    for (int i = 0; i < 8; i++) mid.state[i] = ipad_state[i];
    sha256_transform(&mid, first_block);

    // Every subsequent inner and outer hash hashes exactly 32 bytes after the
    // 64-byte pad (96 bytes = 768 bits), so words[8..15] are constant.
    uint32_t words[16] = { 0 };
    words[8] = 0x80000000U;
    words[15] = 768U;

    uint32_t st[8];
    uint32_t acc[8];
    for (int i = 0; i < 8; i++) words[i] = mid.state[i];
    for (int i = 0; i < 8; i++) st[i] = opad_state[i];
    sha256_transform_words(st, words);
    for (int i = 0; i < 8; i++) acc[i] = st[i];

    for (uint32_t iteration = 1; iteration < iterations; iteration++) {
        for (int i = 0; i < 8; i++) words[i] = st[i];
        for (int i = 0; i < 8; i++) st[i] = ipad_state[i];
        sha256_transform_words(st, words);

        for (int i = 0; i < 8; i++) words[i] = st[i];
        for (int i = 0; i < 8; i++) st[i] = opad_state[i];
        sha256_transform_words(st, words);

        for (int i = 0; i < 8; i++) acc[i] ^= st[i];
    }

    for (int i = 0; i < 8; i++) {
        output[i * 4]     = (uint8_t)(acc[i] >> 24);
        output[i * 4 + 1] = (uint8_t)(acc[i] >> 16);
        output[i * 4 + 2] = (uint8_t)(acc[i] >> 8);
        output[i * 4 + 3] = (uint8_t)(acc[i]);
    }

    neva_secure_clear(&mid, sizeof(mid));
    neva_secure_clear(ipad_state, sizeof(ipad_state));
    neva_secure_clear(opad_state, sizeof(opad_state));
    neva_secure_clear(first_block, sizeof(first_block));
    neva_secure_clear(words, sizeof(words));
    neva_secure_clear(st, sizeof(st));
    neva_secure_clear(acc, sizeof(acc));
    return 0;
}
