#include "arch_sha256.h"
#include "boot_bundle_format.h"

#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef enum {
    DISPATCH_FALLBACK = 0,
    DISPATCH_PARTIAL = 1,
    DISPATCH_FULL = 2,
} DispatchMode;

static DispatchMode g_mode = DISPATCH_FALLBACK;
static size_t g_hook_calls = 0;
static size_t g_hook_multi_block_calls = 0;
static size_t g_hook_single_block_calls = 0;
static size_t g_hook_blocks_handled = 0;

static const uint32_t g_ref_k[64] = {
    0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U,
    0x3956c25bU, 0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U,
    0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U,
    0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U, 0xc19bf174U,
    0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU,
    0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU,
    0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U,
    0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U,
    0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU, 0x53380d13U,
    0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
    0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U,
    0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U,
    0x19a4c116U, 0x1e376c08U, 0x2748774cU, 0x34b0bcb5U,
    0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
    0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U,
    0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U,
};

static uint32_t rotr32(uint32_t x, uint32_t n) {
    return (x >> n) | (x << (32U - n));
}

static void ref_sha256_block(uint32_t state[8], const uint8_t block[64]) {
    uint32_t w[64];
    for (uint32_t i = 0; i < 16U; i++) {
        w[i] = ((uint32_t)block[i * 4U] << 24)
            | ((uint32_t)block[i * 4U + 1U] << 16)
            | ((uint32_t)block[i * 4U + 2U] << 8)
            | (uint32_t)block[i * 4U + 3U];
    }
    for (uint32_t i = 16U; i < 64U; i++) {
        uint32_t s0 = rotr32(w[i - 15U], 7U) ^ rotr32(w[i - 15U], 18U) ^ (w[i - 15U] >> 3U);
        uint32_t s1 = rotr32(w[i - 2U], 17U) ^ rotr32(w[i - 2U], 19U) ^ (w[i - 2U] >> 10U);
        w[i] = w[i - 16U] + s0 + w[i - 7U] + s1;
    }

    uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
    uint32_t e = state[4], f = state[5], g = state[6], h = state[7];
    for (uint32_t i = 0; i < 64U; i++) {
        uint32_t S1 = rotr32(e, 6U) ^ rotr32(e, 11U) ^ rotr32(e, 25U);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + S1 + ch + g_ref_k[i] + w[i];
        uint32_t S0 = rotr32(a, 2U) ^ rotr32(a, 13U) ^ rotr32(a, 22U);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + maj;
        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }
    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
    state[5] += f;
    state[6] += g;
    state[7] += h;
}

static void ref_sha256(const uint8_t* data, size_t size, uint8_t digest[32]) {
    uint32_t state[8] = {
        0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U, 0xa54ff53aU,
        0x510e527fU, 0x9b05688cU, 0x1f83d9abU, 0x5be0cd19U,
    };
    size_t offset = 0;
    while (offset + 64U <= size) {
        ref_sha256_block(state, data + offset);
        offset += 64U;
    }
    uint8_t tail[128];
    memset(tail, 0, sizeof(tail));
    size_t rem = size - offset;
    if (rem > 0U) memcpy(tail, data + offset, rem);
    tail[rem] = 0x80U;
    size_t total_tail = (rem + 1U > 56U) ? 128U : 64U;
    uint64_t bit_len = (uint64_t)size * 8ULL;
    for (uint32_t i = 0; i < 8U; i++) {
        tail[total_tail - 8U + i] = (uint8_t)(bit_len >> ((7U - i) * 8U));
    }
    ref_sha256_block(state, tail);
    if (total_tail == 128U) ref_sha256_block(state, tail + 64U);
    for (uint32_t i = 0; i < 8U; i++) {
        digest[i * 4U] = (uint8_t)(state[i] >> 24);
        digest[i * 4U + 1U] = (uint8_t)(state[i] >> 16);
        digest[i * 4U + 2U] = (uint8_t)(state[i] >> 8);
        digest[i * 4U + 3U] = (uint8_t)state[i];
    }
}

// Strong override of the hosted weak default to exercise dispatch paths.
size_t arch_sha256_transform_blocks(uint32_t state[8],
                                    const uint8_t* blocks,
                                    size_t block_count) {
    g_hook_calls++;
    if (block_count == 1U) {
        g_hook_single_block_calls++;
    } else if (block_count > 1U) {
        g_hook_multi_block_calls++;
    }
    if (g_mode == DISPATCH_FALLBACK) return 0U;

    size_t take = (g_mode == DISPATCH_PARTIAL && block_count > 1U)
        ? 1U : block_count;
    for (size_t i = 0; i < take; i++) {
        ref_sha256_block(state, blocks + i * 64U);
    }
    g_hook_blocks_handled += take;
    return take;
}

static void put_le16(uint8_t* p, uint16_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void put_le32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void put_le64(uint8_t* p, uint64_t v) {
    put_le32(p, (uint32_t)v);
    put_le32(p + 4, (uint32_t)(v >> 32));
}

static uint8_t hex_nibble(char c) {
    if (c >= '0' && c <= '9') return (uint8_t)(c - '0');
    if (c >= 'a' && c <= 'f') return (uint8_t)(c - 'a' + 10);
    assert(0);
    return 0;
}

static void parse_hex32(const char* hex, uint8_t out[32]) {
    assert(strlen(hex) == 64U);
    for (size_t i = 0; i < 32U; i++) {
        out[i] = (uint8_t)((hex_nibble(hex[i * 2U]) << 4) | hex_nibble(hex[i * 2U + 1U]));
    }
}

static uint8_t* build_single_artifact_bundle(const uint8_t* payload,
                                             size_t payload_size,
                                             const uint8_t expected_sha256[32],
                                             size_t* out_size) {
    size_t payload_offset = NEVA_BOOT_BUNDLE_HEADER_SIZE + NEVA_BOOT_BUNDLE_ENTRY_SIZE;
    size_t total_size = payload_offset
        + ((payload_size + (NEVA_BOOT_BUNDLE_ALIGNMENT - 1U))
           & ~(size_t)(NEVA_BOOT_BUNDLE_ALIGNMENT - 1U));
    uint8_t* buf = calloc(1U, total_size);
    assert(buf != NULL);

    put_le32(buf + 0, NEVA_BOOT_BUNDLE_MAGIC);
    put_le16(buf + 4, NEVA_BOOT_BUNDLE_FORMAT_VERSION);
    put_le16(buf + 6, NEVA_BOOT_BUNDLE_HEADER_SIZE);
    put_le32(buf + 12, 1U);
    put_le32(buf + 16, NEVA_BOOT_BUNDLE_ENTRY_SIZE);
    put_le64(buf + 24, total_size);
    put_le64(buf + 32, NEVA_BOOT_BUNDLE_HEADER_SIZE);
    put_le64(buf + 40, payload_offset);
    put_le64(buf + 48, total_size);
    put_le32(buf + 60, NEVA_BOOT_DIGEST_SHA256);

    uint8_t* entry = buf + NEVA_BOOT_BUNDLE_HEADER_SIZE;
    memcpy(entry, "vec", 3U);
    put_le32(entry + 32, NEVA_BOOT_ARTIFACT_DATA);
    put_le64(entry + 40, payload_offset);
    put_le64(entry + 48, payload_size);
    memcpy(entry + 56, expected_sha256, 32U);

    if (payload_size > 0U) {
        memcpy(buf + payload_offset, payload, payload_size);
    }

    uint8_t desc_digest[32];
    ref_sha256(buf, payload_offset, desc_digest);
    memcpy(buf + 64, desc_digest, 8U);
    memcpy(buf + 72, desc_digest, 32U);

    *out_size = total_size;
    return buf;
}

static void check_vector(const uint8_t* data, size_t size, const char* expected_hex) {
    uint8_t expected[32];
    parse_hex32(expected_hex, expected);

    size_t bundle_size = 0;
    uint8_t* bundle = build_single_artifact_bundle(data, size, expected, &bundle_size);

    for (int mode = DISPATCH_FALLBACK; mode <= DISPATCH_FULL; mode++) {
        g_mode = (DispatchMode)mode;
        g_hook_calls = 0;
        g_hook_multi_block_calls = 0;
        g_hook_single_block_calls = 0;
        g_hook_blocks_handled = 0;

        NevaBootBundleView view;
        NevaStatus status = boot_bundle_validate(
            bundle, bundle_size, NEVA_BOOT_TRUST_EMBEDDED, 0, NULL, NULL, &view);
        assert(status == NEVA_STATUS_OK);
        assert(g_hook_calls > 0U);
        if (size >= 128U) {
            assert(g_hook_multi_block_calls > 0U);
        }
        if (mode == DISPATCH_FALLBACK) {
            assert(g_hook_blocks_handled == 0U);
        } else {
            assert(g_hook_blocks_handled > 0U);
        }

        if (size > 0U) {
            size_t payload_offset = NEVA_BOOT_BUNDLE_HEADER_SIZE + NEVA_BOOT_BUNDLE_ENTRY_SIZE;
            bundle[payload_offset + size - 1U] ^= 0x01U;
            status = boot_bundle_validate(
                bundle, bundle_size, NEVA_BOOT_TRUST_EMBEDDED, 0, NULL, NULL, &view);
            assert(status == NEVA_STATUS_IO);
            bundle[payload_offset + size - 1U] ^= 0x01U;
        }
    }

    free(bundle);
}

int main(void) {
    uint8_t a55[55];
    uint8_t a64[64];
    uint8_t a1000[1000];
    memset(a55, 'a', sizeof(a55));
    memset(a64, 'a', sizeof(a64));
    memset(a1000, 'a', sizeof(a1000));

    check_vector((const uint8_t*)"", 0U,
                 "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    check_vector((const uint8_t*)"abc", 3U,
                 "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    check_vector(a55, sizeof(a55),
                 "9f4390f8d30c2dd92ec9f095b65e2b9ae9b0a925a5258e241c9f1e910f734318");
    check_vector((const uint8_t*)"abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq",
                 56U,
                 "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    check_vector(a64, sizeof(a64),
                 "ffe054fe7ae0cb6dc65c3af9b61d5209f439851db43d0ba5997337df154668eb");
    check_vector(
        (const uint8_t*)"abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmnhijklmno"
                        "ijklmnopjklmnopqklmnopqrlmnopqrsmnopqrstnopqrstu",
        112U,
        "cf5b16a778af8380036ce59e7b0492370b249b11e8f07a51afac45037afee9d1");
    check_vector(a1000, sizeof(a1000),
                 "41edece42d63e8d9bf515a9ba6932e1c20cbc9f5a5d134645adb5db1b9737ea3");

    puts("sha256_dispatch_test: PASS");
    return 0;
}
