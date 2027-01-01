#define _POSIX_C_SOURCE 200809L

#include "boot_bundle_format.h"
#include "../../core/boot_bundle_ed25519.c"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int expect(int condition, const char* message) {
    if (condition) return 0;
    fprintf(stderr, "boot_bundle_test: FAIL: %s\n", message);
    return 1;
}

static uint8_t* read_file(const char* path, size_t* size) {
    FILE* file = fopen(path, "rb");
    if (!file) return NULL;
    if (fseek(file, 0, SEEK_END) != 0) {
        fclose(file);
        return NULL;
    }
    long length = ftell(file);
    if (length <= 0 || fseek(file, 0, SEEK_SET) != 0) {
        fclose(file);
        return NULL;
    }
    uint8_t* bytes = malloc((size_t)length);
    if (!bytes || fread(bytes, 1, (size_t)length, file) != (size_t)length) {
        free(bytes);
        fclose(file);
        return NULL;
    }
    fclose(file);
    *size = (size_t)length;
    return bytes;
}

static uint64_t read_le64(const uint8_t* bytes) {
    uint64_t value = 0;
    for (uint32_t index = 0; index < 8; index++) {
        value |= (uint64_t)bytes[index] << (index * 8U);
    }
    return value;
}

static int verify_fixture_signature(void* context, const uint8_t key_id[32],
                                    const uint8_t digest[32],
                                    const uint8_t signature[64]) {
    int* calls = context;
    (*calls)++;
    uint8_t difference = 0;
    uint8_t digest_value = 0;
    for (size_t index = 0; index < 32; index++) {
        difference |= key_id[index] ^ 0x11U;
        digest_value |= digest[index];
    }
    for (size_t index = 0; index < 64; index++) {
        difference |= signature[index] ^ 0x22U;
    }
    return difference == 0 && digest_value != 0;
}

static int test_embedded(const char* path) {
    size_t size = 0;
    uint8_t* bytes = read_file(path, &size);
    int failed = expect(bytes != NULL, "read embedded fixture");
    if (!bytes) return failed;

    NevaBootBundleView view;
    failed += expect(boot_bundle_validate(bytes, size, NEVA_BOOT_TRUST_EMBEDDED, 0,
                                          NULL, NULL, &view)
                         == NEVA_STATUS_OK,
                     "validate embedded bundle");
    failed += expect(view.artifact_count == 3 + NEVA_USB_SERVICE, "production artifact count");
    failed += expect(view.bundle_id != 0, "nonzero bundle identity");

    NevaBootArtifactView artifact;
    failed += expect(boot_bundle_find(&view, "usbcheck", 8, &artifact)
                         == (NEVA_USB_SERVICE ? NEVA_STATUS_OK : NEVA_STATUS_NOT_FOUND),
                     "USB qualification artifact matches profile");
    failed += expect(boot_bundle_find(&view, "init", 4, &artifact)
                         == NEVA_STATUS_OK,
                     "find executable");
    failed += expect(artifact.kind == NEVA_BOOT_ARTIFACT_EXECUTABLE
                         && artifact.size != 0,
                     "executable metadata");
    failed += expect(boot_bundle_find(&view, "manifest.base", 13, &artifact)
                         == NEVA_STATUS_OK
                         && artifact.kind == NEVA_BOOT_ARTIFACT_MANIFEST,
                     "find manifest");
    failed += expect(boot_bundle_find(&view, "missing", 7, &artifact)
                         == NEVA_STATUS_NOT_FOUND,
                     "missing artifact");
    failed += expect(boot_bundle_find(&view, "bad/name", 8, &artifact)
                         == NEVA_STATUS_INVALID_ARGUMENT,
                     "reject path-like name");
    failed += expect(boot_bundle_validate(bytes, size, NEVA_BOOT_TRUST_EXTERNAL, 0,
                                          NULL, NULL, &view)
                         == NEVA_STATUS_ACCESS_DENIED,
                     "embedded bytes cannot claim external trust");

    uint64_t payload_offset = read_le64(bytes + 40);
    bytes[payload_offset] ^= 0x80U;
    failed += expect(boot_bundle_validate(bytes, size, NEVA_BOOT_TRUST_EMBEDDED, 0,
                                          NULL, NULL, &view)
                         == NEVA_STATUS_IO,
                     "reject modified artifact bytes");
    failed += expect(view.bytes == NULL && view.artifact_count == 0,
                     "failure does not publish a partial view");
    bytes[payload_offset] ^= 0x80U;

    uint8_t original_name = bytes[NEVA_BOOT_BUNDLE_HEADER_SIZE];
    bytes[NEVA_BOOT_BUNDLE_HEADER_SIZE] = '/';
    failed += expect(boot_bundle_validate(bytes, size, NEVA_BOOT_TRUST_EMBEDDED, 0,
                                          NULL, NULL, &view)
                         == NEVA_STATUS_INVALID_ARGUMENT,
                     "reject path-like directory entry");
    bytes[NEVA_BOOT_BUNDLE_HEADER_SIZE] = original_name;

    bytes[24] ^= 1U;
    failed += expect(boot_bundle_validate(bytes, size, NEVA_BOOT_TRUST_EMBEDDED, 0,
                                          NULL, NULL, &view)
                         == NEVA_STATUS_INVALID_ARGUMENT,
                     "reject noncanonical total size");
    free(bytes);
    return failed;
}

static int test_external(const char* path) {
    size_t size = 0;
    uint8_t* bytes = read_file(path, &size);
    int failed = expect(bytes != NULL, "read external fixture");
    if (!bytes) return failed;

    NevaBootBundleView view;
    failed += expect(boot_bundle_validate(bytes, size, NEVA_BOOT_TRUST_EXTERNAL, 0,
                                          NULL, NULL, &view)
                         == NEVA_STATUS_ACCESS_DENIED,
                     "external bundle requires verifier");
    int calls = 0;
    failed += expect(boot_bundle_validate(
                         bytes, size, NEVA_BOOT_TRUST_EXTERNAL, 7,
                         verify_fixture_signature, &calls, &view)
                         == NEVA_STATUS_OK,
                     "external verifier authorizes fixture");
    failed += expect(calls == 1 && view.rollback_index == 7,
                     "signature verifier and rollback index");
    failed += expect(boot_bundle_validate(
                         bytes, size, NEVA_BOOT_TRUST_EXTERNAL, 8,
                         verify_fixture_signature, &calls, &view)
                         == NEVA_STATUS_ACCESS_DENIED,
                     "reject external rollback below policy floor");
    failed += expect(boot_bundle_validate(bytes, size, NEVA_BOOT_TRUST_EMBEDDED, 0,
                                          NULL, NULL, &view)
                         == NEVA_STATUS_ACCESS_DENIED,
                     "external bytes cannot claim embedded trust");

    bytes[size - 1] ^= 1U;
    calls = 0;
    failed += expect(boot_bundle_validate(
                         bytes, size, NEVA_BOOT_TRUST_EXTERNAL, 7,
                         verify_fixture_signature, &calls, &view)
                         == NEVA_STATUS_ACCESS_DENIED,
                     "reject modified signature");
    free(bytes);
    return failed;
}

static uint8_t parse_hex_nibble(char c) {
    if (c >= '0' && c <= '9') return (uint8_t)(c - '0');
    if (c >= 'a' && c <= 'f') return (uint8_t)(c - 'a' + 10);
    if (c >= 'A' && c <= 'F') return (uint8_t)(c - 'A' + 10);
    return 0;
}

static void decode_hex(const char* hex, uint8_t* out, size_t out_len) {
    for (size_t i = 0; i < out_len; i++) {
        out[i] = (uint8_t)((parse_hex_nibble(hex[2U * i]) << 4)
                           | parse_hex_nibble(hex[2U * i + 1U]));
    }
}

static void put_le16(uint8_t* dst, uint16_t val) {
    dst[0] = (uint8_t)val;
    dst[1] = (uint8_t)(val >> 8);
}

static void put_le32(uint8_t* dst, uint32_t val) {
    dst[0] = (uint8_t)val;
    dst[1] = (uint8_t)(val >> 8);
    dst[2] = (uint8_t)(val >> 16);
    dst[3] = (uint8_t)(val >> 24);
}

static void put_le64(uint8_t* dst, uint64_t val) {
    put_le32(dst, (uint32_t)val);
    put_le32(dst + 4, (uint32_t)(val >> 32));
}

static int test_ed25519_rfc8032(void) {
    int failed = 0;

    // RFC 8032 Section 7.1 TEST 1 (empty message)
    uint8_t pk1[32], sig1[64];
    decode_hex("d75a980182b10ab7d54bfed3c964073a"
               "0ee172f3daa62325af021a68f707511a", pk1, 32);
    decode_hex("e5564300c360ac729086e2cc806e828a"
               "84877f1eb8e5d974d873e06522490155"
               "5fb8821590a33bacc61e39701cf9b46b"
               "d25bf5f0595bbe24655141438e7a100b", sig1, 64);
    failed += expect(boot_bundle_ed25519_verify(pk1, NULL, 0, sig1) == 1,
                     "RFC 8032 TEST 1 (empty message, NULL ptr)");
    failed += expect(boot_bundle_ed25519_verify(pk1, (const uint8_t*)"", 0, sig1) == 1,
                     "RFC 8032 TEST 1 (empty message)");

    // RFC 8032 Section 7.1 TEST 2 (1-byte message 0x72)
    uint8_t pk2[32], sig2[64];
    const uint8_t msg2[1] = { 0x72U };
    decode_hex("3d4017c3e843895a92b70aa74d1b7ebc"
               "9c982ccf2ec4968cc0cd55f12af4660c", pk2, 32);
    decode_hex("92a009a9f0d4cab8720e820b5f642540"
               "a2b27b5416503f8fb3762223ebdb69da"
               "085ac1e43e15996e458f3613d0f11d8c"
               "387b2eaeb4302aeeb00d291612bb0c00", sig2, 64);
    failed += expect(boot_bundle_ed25519_verify(pk2, msg2, sizeof(msg2), sig2) == 1,
                     "RFC 8032 TEST 2 (1-byte message)");

    // RFC 8032 Section 7.1 TEST 3 (2-byte message 0xaf82)
    uint8_t pk3[32], sig3[64];
    const uint8_t msg3[2] = { 0xafU, 0x82U };
    decode_hex("fc51cd8e6218a1a38da47ed00230f058"
               "0816ed13ba3303ac5deb911548908025", pk3, 32);
    decode_hex("6291d657deec24024827e69c3abe01a3"
               "0ce548a284743a445e3680d7db5ac3ac"
               "18ff9b538d16f290ae67f760984dc659"
               "4a7c15e9716ed28dc027beceea1ec40a", sig3, 64);
    failed += expect(boot_bundle_ed25519_verify(pk3, msg3, sizeof(msg3), sig3) == 1,
                     "RFC 8032 TEST 3 (2-byte message)");

    // RFC 8032 Section 7.1 TEST SHA(abc) (64-byte message)
    uint8_t pk_sha[32], msg_sha[64], sig_sha[64];
    decode_hex("ec172b93ad5e563bf4932c70e1245034"
               "c35467ef2efd4d64ebf819683467e2bf", pk_sha, 32);
    decode_hex("ddaf35a193617abacc417349ae204131"
               "12e6fa4e89a97ea20a9eeee64b55d39a"
               "2192992a274fc1a836ba3c23a3feebbd"
               "454d4423643ce80e2a9ac94fa54ca49f", msg_sha, 64);
    decode_hex("dc2a4459e7369633a52b1bf277839a00"
               "201009a3efbf3ecb69bea2186c26b589"
               "09351fc9ac90b3ecfdfbc7c66431e030"
               "3dca179c138ac17ad9bef1177331a704", sig_sha, 64);
    failed += expect(
        boot_bundle_ed25519_verify(pk_sha, msg_sha, sizeof(msg_sha), sig_sha) == 1,
        "RFC 8032 TEST SHA(abc) (64-byte message)");

    // Multi-block SHA-512 message (257 bytes spans 3 SHA-512 blocks)
    uint8_t msg_multi[257], sig3_multi[64];
    for (size_t i = 0; i < sizeof(msg_multi); i++) {
        msg_multi[i] = (uint8_t)((i * 37U + 11U) & 0xFFU);
    }
    decode_hex("f85d17573fc321b51d99e86bde173cfd"
               "a4f2e8027455b34272ff1b807944c74c"
               "ce2e5634d202536bb885fcbb1b69231f"
               "27a100524aef1cd0d2a23bf721a7f103", sig3_multi, 64);
    failed += expect(
        boot_bundle_ed25519_verify(pk3, msg_multi, sizeof(msg_multi), sig3_multi) == 1,
        "Ed25519 multi-block SHA-512 message (257 bytes)");

    // Negative: NULL inputs
    failed += expect(boot_bundle_ed25519_verify(NULL, msg2, 1, sig2) == 0,
                     "reject NULL public key");
    failed += expect(boot_bundle_ed25519_verify(pk2, msg2, 1, NULL) == 0,
                     "reject NULL signature");
    failed += expect(boot_bundle_ed25519_verify(pk2, NULL, 1, sig2) == 0,
                     "reject NULL message with nonzero length");

    // Negative: single-bit flips in R, S, public key, and message
    uint8_t bad_sig[64];
    memcpy(bad_sig, sig2, 64);
    bad_sig[0] ^= 0x01U;
    failed += expect(boot_bundle_ed25519_verify(pk2, msg2, sizeof(msg2), bad_sig) == 0,
                     "reject flipped bit in signature R");
    memcpy(bad_sig, sig2, 64);
    bad_sig[32] ^= 0x01U;
    failed += expect(boot_bundle_ed25519_verify(pk2, msg2, sizeof(msg2), bad_sig) == 0,
                     "reject flipped bit in signature S");
    uint8_t bad_pk[32];
    memcpy(bad_pk, pk2, 32);
    bad_pk[0] ^= 0x01U;
    failed += expect(boot_bundle_ed25519_verify(bad_pk, msg2, sizeof(msg2), sig2) == 0,
                     "reject wrong public key");
    uint8_t bad_msg[1] = { 0x73U };
    failed += expect(boot_bundle_ed25519_verify(pk2, bad_msg, sizeof(bad_msg), sig2) == 0,
                     "reject modified message");

    // Negative: non-canonical S >= L (S == L, S == L + 1, S with top bits set)
    memcpy(bad_sig, sig1, 64);
    memcpy(bad_sig + 32, g_ed25519_l, 32);
    failed += expect(boot_bundle_ed25519_verify(pk1, NULL, 0, bad_sig) == 0,
                     "reject non-canonical S == L");
    bad_sig[32] += 1U;
    failed += expect(boot_bundle_ed25519_verify(pk1, NULL, 0, bad_sig) == 0,
                     "reject non-canonical S == L + 1");
    memcpy(bad_sig, sig1, 64);
    bad_sig[63] |= 0x80U;
    failed += expect(boot_bundle_ed25519_verify(pk1, NULL, 0, bad_sig) == 0,
                     "reject S with high bits set");

    // Negative: non-canonical y >= p (y == p and y == p + 1) in A and R
    uint8_t noncanon_p[32];
    memcpy(noncanon_p, g_ed25519_p_bytes, 32);
    memcpy(bad_sig, sig1, 64);
    memcpy(bad_sig, noncanon_p, 32);
    failed += expect(boot_bundle_ed25519_verify(noncanon_p, NULL, 0, sig1) == 0,
                     "reject non-canonical public key y == p");
    failed += expect(boot_bundle_ed25519_verify(pk1, NULL, 0, bad_sig) == 0,
                     "reject non-canonical signature R y == p");
    noncanon_p[0] = 0xeeU;
    memcpy(bad_sig, noncanon_p, 32);
    failed += expect(boot_bundle_ed25519_verify(noncanon_p, NULL, 0, sig1) == 0,
                     "reject non-canonical public key y == p + 1");
    failed += expect(boot_bundle_ed25519_verify(pk1, NULL, 0, bad_sig) == 0,
                     "reject non-canonical signature R y == p + 1");

    // Negative: non-canonical zero x with sign bit 1 (y == 1 and y == p - 1)
    uint8_t noncanon_zero_pos[32] = { 0 };
    noncanon_zero_pos[0] = 0x01U;
    noncanon_zero_pos[31] = 0x80U;
    uint8_t noncanon_zero_neg[32];
    memcpy(noncanon_zero_neg, g_ed25519_p_bytes, 32);
    noncanon_zero_neg[0] = 0xecU;
    noncanon_zero_neg[31] = 0xffU;
    failed += expect(boot_bundle_ed25519_verify(noncanon_zero_pos, NULL, 0, sig1) == 0,
                     "reject non-canonical zero-x sign=1 (y=1)");
    failed += expect(boot_bundle_ed25519_verify(noncanon_zero_neg, NULL, 0, sig1) == 0,
                     "reject non-canonical zero-x sign=1 (y=p-1)");

    // Negative: all 8 small-order torsion points rejected as public key or R
    static const char* const torsion_hex[8] = {
        "0000000000000000000000000000000000000000000000000000000000000000",
        "0000000000000000000000000000000000000000000000000000000000000080",
        "0100000000000000000000000000000000000000000000000000000000000000",
        "26e8958fc2b227b045c3f489f2ef98f0d5dfac05d3c63339b13802886d53fc05",
        "26e8958fc2b227b045c3f489f2ef98f0d5dfac05d3c63339b13802886d53fc85",
        "c7176a703d4dd84fba3c0b760d10670f2a2053fa2c39ccc64ec7fd7792ac037a",
        "c7176a703d4dd84fba3c0b760d10670f2a2053fa2c39ccc64ec7fd7792ac03fa",
        "ecffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f",
    };
    uint8_t zero_s_sig[64];
    memset(zero_s_sig, 0, sizeof(zero_s_sig));
    for (size_t i = 0; i < 8U; i++) {
        uint8_t torsion[32];
        decode_hex(torsion_hex[i], torsion, 32);
        memcpy(zero_s_sig, torsion, 32);
        failed += expect(boot_bundle_ed25519_verify(torsion, NULL, 0, zero_s_sig) == 0,
                         "reject small-order torsion key and R with S=0");
        memcpy(bad_sig, sig1, 64);
        memcpy(bad_sig, torsion, 32);
        failed += expect(boot_bundle_ed25519_verify(pk1, NULL, 0, bad_sig) == 0,
                         "reject small-order torsion R");
        failed += expect(boot_bundle_ed25519_verify(torsion, NULL, 0, sig1) == 0,
                         "reject small-order torsion public key");
    }

    return failed;
}

static size_t build_signed_external_bundle(uint8_t out[336],
                                           uint64_t rollback_index,
                                           const uint8_t key_id[32],
                                           const uint8_t sig[64]) {
    static const uint8_t payload[16] = {
        'N', 'E', 'V', 'A', '_', 'I', 'N', 'I',
        'T', '_', 'B', 'I', 'N', '_', 'V', '1',
    };
    const size_t payload_offset = NEVA_BOOT_BUNDLE_HEADER_SIZE
        + NEVA_BOOT_BUNDLE_ENTRY_SIZE; // 224
    const size_t sig_offset = payload_offset + sizeof(payload); // 240
    const size_t total_size = sig_offset + NEVA_BOOT_BUNDLE_SIGNATURE_SIZE; // 336

    memset(out, 0, total_size);
    put_le32(out + 0, NEVA_BOOT_BUNDLE_MAGIC);
    put_le16(out + 4, NEVA_BOOT_BUNDLE_FORMAT_VERSION);
    put_le16(out + 6, NEVA_BOOT_BUNDLE_HEADER_SIZE);
    put_le32(out + 8, NEVA_BOOT_BUNDLE_FLAG_EXTERNAL);
    put_le32(out + 12, 1U);
    put_le32(out + 16, NEVA_BOOT_BUNDLE_ENTRY_SIZE);
    put_le32(out + 20, NEVA_BOOT_SIGNATURE_ED25519);
    put_le64(out + 24, total_size);
    put_le64(out + 32, NEVA_BOOT_BUNDLE_HEADER_SIZE);
    put_le64(out + 40, payload_offset);
    put_le64(out + 48, sig_offset);
    put_le32(out + 56, NEVA_BOOT_BUNDLE_SIGNATURE_SIZE);
    put_le32(out + 60, NEVA_BOOT_DIGEST_SHA256);
    put_le64(out + 104, rollback_index);

    uint8_t* entry = out + NEVA_BOOT_BUNDLE_HEADER_SIZE;
    memcpy(entry, "init", 4U);
    put_le32(entry + 32, NEVA_BOOT_ARTIFACT_EXECUTABLE);
    put_le32(entry + 36,
             NEVA_BOOT_ARTIFACT_FLAG_REQUIRED | NEVA_BOOT_ARTIFACT_FLAG_RECOVERY);
    put_le64(entry + 40, payload_offset);
    put_le64(entry + 48, sizeof(payload));
    boot_bundle_sha256(payload, sizeof(payload), entry + 56);

    memcpy(out + payload_offset, payload, sizeof(payload));

    uint8_t digest[32];
    boot_bundle_sha256(out, payload_offset, digest);
    memcpy(out + 64, digest, 8U);
    memcpy(out + 72, digest, 32U);

    memcpy(out + sig_offset, key_id, 32U);
    memcpy(out + sig_offset + 32U, sig, 64U);
    return total_size;
}

static int test_external_ed25519_bundle(void) {
    int failed = 0;

    uint8_t pk1[32], pk2[32], kid1[32], kid2[32], expected_kid1[32];
    uint8_t sig42[64], sig43[64];
    decode_hex("d75a980182b10ab7d54bfed3c964073a"
               "0ee172f3daa62325af021a68f707511a", pk1, 32);
    decode_hex("3d4017c3e843895a92b70aa74d1b7ebc"
               "9c982ccf2ec4968cc0cd55f12af4660c", pk2, 32);
    decode_hex("21fe31dfa154a261626bf854046fd227"
               "1b7bed4b6abe45aa58877ef47f9721b9", expected_kid1, 32);
    decode_hex("3b3ad8d681705b1108894ac5d4a3bf9a"
               "9e364543784e75f5159fa63fa743865b"
               "946c9f16200257be6d6a7eb9678cf718"
               "2f22a94db19da7bd73901ef910c5130c", sig42, 64);
    decode_hex("01601c74a9fe2b45ae145892d28f5eb5"
               "e387e812051c28cbd74952d7e67dca23"
               "44cc5c8cd1f8b23c65bb29c7ebd17226"
               "ce828bbfbf9e0eb2cfe1bc823f74110d", sig43, 64);

    boot_bundle_ed25519_key_id(pk1, kid1);
    boot_bundle_ed25519_key_id(pk2, kid2);
    failed += expect(memcmp(kid1, expected_kid1, 32U) == 0,
                     "ed25519 key_id matches SHA-256(public_key)");

    NevaBootTrustedKey keys[2];
    memcpy(keys[0].key_id, kid1, 32U);
    memcpy(keys[0].public_key, pk1, 32U);
    keys[0].flags = NEVA_BOOT_TRUSTED_KEY_ACTIVE;
    memcpy(keys[1].key_id, kid2, 32U);
    memcpy(keys[1].public_key, pk2, 32U);
    keys[1].flags = NEVA_BOOT_TRUSTED_KEY_ACTIVE;
    NevaBootKeyStore store = { .keys = keys, .key_count = 2U };

    uint8_t bundle42[336], bundle43[336];
    size_t len42 = build_signed_external_bundle(bundle42, 42, kid1, sig42);
    size_t len43 = build_signed_external_bundle(bundle43, 43, kid1, sig43);

    NevaBootBundleView view;
    failed += expect(boot_bundle_validate(
                         bundle42, len42, NEVA_BOOT_TRUST_EXTERNAL, 42,
                         boot_bundle_verify_ed25519, &store, &view)
                         == NEVA_STATUS_OK
                     && view.rollback_index == 42 && view.artifact_count == 1,
                     "accept real Ed25519-signed external bundle (rollback 42)");
    failed += expect(boot_bundle_validate(
                         bundle43, len43, NEVA_BOOT_TRUST_EXTERNAL, 42,
                         boot_bundle_verify_ed25519, &store, &view)
                         == NEVA_STATUS_OK
                     && view.rollback_index == 43,
                     "accept newer Ed25519-signed external bundle (rollback 43)");

    // Rollback floor violation
    failed += expect(boot_bundle_validate(
                         bundle42, len42, NEVA_BOOT_TRUST_EXTERNAL, 43,
                         boot_bundle_verify_ed25519, &store, &view)
                         == NEVA_STATUS_ACCESS_DENIED
                     && view.bytes == NULL && view.artifact_count == 0,
                     "reject valid signed bundle below rollback floor");

    // Forged signature (flipped bit in R and S)
    bundle42[len42 - 64U] ^= 0x01U;
    failed += expect(boot_bundle_validate(
                         bundle42, len42, NEVA_BOOT_TRUST_EXTERNAL, 42,
                         boot_bundle_verify_ed25519, &store, &view)
                         == NEVA_STATUS_ACCESS_DENIED
                     && view.bytes == NULL,
                     "reject forged Ed25519 signature (R bit flip)");
    bundle42[len42 - 64U] ^= 0x01U;
    bundle42[len42 - 1U] ^= 0x01U;
    failed += expect(boot_bundle_validate(
                         bundle42, len42, NEVA_BOOT_TRUST_EXTERNAL, 42,
                         boot_bundle_verify_ed25519, &store, &view)
                         == NEVA_STATUS_ACCESS_DENIED
                     && view.bytes == NULL,
                     "reject forged Ed25519 signature (S bit flip)");
    bundle42[len42 - 1U] ^= 0x01U;

    // Wrong key store (only key 2 trusted)
    NevaBootKeyStore wrong_store = { .keys = &keys[1], .key_count = 1U };
    failed += expect(boot_bundle_validate(
                         bundle42, len42, NEVA_BOOT_TRUST_EXTERNAL, 42,
                         boot_bundle_verify_ed25519, &wrong_store, &view)
                         == NEVA_STATUS_ACCESS_DENIED,
                     "reject bundle signed by untrusted key");

    // Revoked key
    NevaBootTrustedKey revoked_key = keys[0];
    revoked_key.flags = NEVA_BOOT_TRUSTED_KEY_ACTIVE | NEVA_BOOT_TRUSTED_KEY_REVOKED;
    NevaBootKeyStore revoked_store = { .keys = &revoked_key, .key_count = 1U };
    failed += expect(boot_bundle_validate(
                         bundle42, len42, NEVA_BOOT_TRUST_EXTERNAL, 42,
                         boot_bundle_verify_ed25519, &revoked_store, &view)
                         == NEVA_STATUS_ACCESS_DENIED,
                     "reject bundle signed by revoked key");

    // Inactive key
    NevaBootTrustedKey inactive_key = keys[0];
    inactive_key.flags = 0U;
    NevaBootKeyStore inactive_store = { .keys = &inactive_key, .key_count = 1U };
    failed += expect(boot_bundle_validate(
                         bundle42, len42, NEVA_BOOT_TRUST_EXTERNAL, 42,
                         boot_bundle_verify_ed25519, &inactive_store, &view)
                         == NEVA_STATUS_ACCESS_DENIED,
                     "reject bundle signed by inactive key");

    // Duplicate key_id with mixed ACTIVE + REVOKED or ACTIVE + INACTIVE or ACTIVE + ACTIVE
    NevaBootTrustedKey dup_active_revoked[2] = { keys[0], revoked_key };
    NevaBootKeyStore dup_ar_store = { .keys = dup_active_revoked, .key_count = 2U };
    failed += expect(boot_bundle_validate(
                         bundle42, len42, NEVA_BOOT_TRUST_EXTERNAL, 42,
                         boot_bundle_verify_ed25519, &dup_ar_store, &view)
                         == NEVA_STATUS_ACCESS_DENIED,
                     "reject key store containing both ACTIVE and REVOKED entries for key_id");

    NevaBootTrustedKey dup_revoked_active[2] = { revoked_key, keys[0] };
    NevaBootKeyStore dup_ra_store = { .keys = dup_revoked_active, .key_count = 2U };
    failed += expect(boot_bundle_validate(
                         bundle42, len42, NEVA_BOOT_TRUST_EXTERNAL, 42,
                         boot_bundle_verify_ed25519, &dup_ra_store, &view)
                         == NEVA_STATUS_ACCESS_DENIED,
                     "reject key store containing REVOKED before ACTIVE entry for key_id");

    NevaBootTrustedKey dup_active_inactive[2] = { keys[0], inactive_key };
    NevaBootKeyStore dup_ai_store = { .keys = dup_active_inactive, .key_count = 2U };
    failed += expect(boot_bundle_validate(
                         bundle42, len42, NEVA_BOOT_TRUST_EXTERNAL, 42,
                         boot_bundle_verify_ed25519, &dup_ai_store, &view)
                         == NEVA_STATUS_ACCESS_DENIED,
                     "reject duplicate key_id across ACTIVE and INACTIVE entries");

    NevaBootTrustedKey dup_active_active[2] = { keys[0], keys[0] };
    NevaBootKeyStore dup_aa_store = { .keys = dup_active_active, .key_count = 2U };
    failed += expect(boot_bundle_validate(
                         bundle42, len42, NEVA_BOOT_TRUST_EXTERNAL, 42,
                         boot_bundle_verify_ed25519, &dup_aa_store, &view)
                         == NEVA_STATUS_ACCESS_DENIED,
                     "reject duplicate ACTIVE key_id entries");

    // Mismatched key_id vs SHA-256(public_key) in key store
    NevaBootTrustedKey mismatched_key = keys[0];
    memcpy(mismatched_key.public_key, pk2, 32U);
    NevaBootKeyStore mismatched_store = { .keys = &mismatched_key, .key_count = 1U };
    failed += expect(boot_bundle_validate(
                         bundle42, len42, NEVA_BOOT_TRUST_EXTERNAL, 42,
                         boot_bundle_verify_ed25519, &mismatched_store, &view)
                         == NEVA_STATUS_ACCESS_DENIED,
                     "reject misconfigured key_id != SHA-256(pubkey)");

    // Tampered payload byte -> SHA-256 mismatch (IO error before signature)
    bundle42[224] ^= 0x80U;
    failed += expect(boot_bundle_validate(
                         bundle42, len42, NEVA_BOOT_TRUST_EXTERNAL, 42,
                         boot_bundle_verify_ed25519, &store, &view)
                         == NEVA_STATUS_IO,
                     "reject tampered external payload bytes");
    bundle42[224] ^= 0x80U;

    // Tampered rollback_index with recomputed descriptor digest -> Ed25519 rejects
    uint8_t tampered_rb[336];
    build_signed_external_bundle(tampered_rb, 99, kid1, sig42);
    failed += expect(boot_bundle_validate(
                         tampered_rb, sizeof(tampered_rb),
                         NEVA_BOOT_TRUST_EXTERNAL, 42,
                         boot_bundle_verify_ed25519, &store, &view)
                         == NEVA_STATUS_ACCESS_DENIED,
                     "reject tampered rollback_index with old signature");

    return failed;
}

static int run_command_quiet(char* const argv[]) {
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            (void)dup2(devnull, STDOUT_FILENO);
            (void)dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        execvp(argv[0], argv);
        _exit(127);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) < 0) return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static int write_file_bytes(const char* path, const void* data, size_t size) {
    FILE* file = fopen(path, "wb");
    if (!file) return -1;
    int ok = fwrite(data, 1, size, file) == size;
    if (fclose(file) != 0) ok = 0;
    return ok ? 0 : -1;
}

static int parse_c_byte_array_field(const char* text, const char* field,
                                    uint8_t* out, size_t count) {
    const char* pos = strstr(text, field);
    if (!pos) return -1;
    pos = strchr(pos, '{');
    if (!pos) return -1;
    pos++;
    for (size_t i = 0; i < count; i++) {
        const char* hex = strstr(pos, "0x");
        if (!hex || !hex[2] || !hex[3]) return -1;
        out[i] = (uint8_t)((parse_hex_nibble(hex[2]) << 4)
                           | parse_hex_nibble(hex[3]));
        pos = hex + 4;
    }
    return 0;
}

static int locate_mkbootbundle(char* out, size_t out_size) {
    static const char suffix[] = "tests/host/boot_bundle_test.c";
    const char* this_file = __FILE__;
    const char* found = strstr(this_file, suffix);
    if (found) {
        size_t prefix_len = (size_t)(found - this_file);
        int written = snprintf(out, out_size, "%.*stools/mkbootbundle.py",
                               (int)prefix_len, this_file);
        if (written > 0 && (size_t)written < out_size
            && access(out, R_OK) == 0) {
            return 0;
        }
    }
    static const char* const fallbacks[] = {
        "tools/mkbootbundle.py",
        "../tools/mkbootbundle.py",
        "../../tools/mkbootbundle.py",
    };
    for (size_t i = 0; i < sizeof(fallbacks) / sizeof(fallbacks[0]); i++) {
        if (access(fallbacks[i], R_OK) == 0) {
            int written = snprintf(out, out_size, "%s", fallbacks[i]);
            if (written > 0 && (size_t)written < out_size) return 0;
        }
    }
    return -1;
}

static int test_mkbootbundle_ed25519_e2e(void) {
    int failed = 0;
    char script[1024];
    failed += expect(locate_mkbootbundle(script, sizeof(script)) == 0,
                     "locate tools/mkbootbundle.py");
    if (failed) return failed;

    char tmp_dir[] = "/tmp/neva-mkbb-test-XXXXXX";
    if (!mkdtemp(tmp_dir)) {
        return expect(0, "create temporary test directory");
    }

    char priv_path[1024], pub_path[1024], header_path[1024];
    char priv2_path[1024], pub2_path[1024];
    char init_path[1024], manifest_path[1024];
    char signed_path[1024], bad_rb_path[1024], tampered_path[1024];
    snprintf(priv_path, sizeof(priv_path), "%s/priv.pem", tmp_dir);
    snprintf(pub_path, sizeof(pub_path), "%s/pub.txt", tmp_dir);
    snprintf(header_path, sizeof(header_path), "%s/keystore.h", tmp_dir);
    snprintf(priv2_path, sizeof(priv2_path), "%s/priv2.pem", tmp_dir);
    snprintf(pub2_path, sizeof(pub2_path), "%s/pub2.txt", tmp_dir);
    snprintf(init_path, sizeof(init_path), "%s/init.bin", tmp_dir);
    snprintf(manifest_path, sizeof(manifest_path), "%s/manifest.bin", tmp_dir);
    snprintf(signed_path, sizeof(signed_path), "%s/signed.bin", tmp_dir);
    snprintf(bad_rb_path, sizeof(bad_rb_path), "%s/bad_rb.bin", tmp_dir);
    snprintf(tampered_path, sizeof(tampered_path), "%s/tampered.bin", tmp_dir);

    char* keygen_args[] = {
        "python3", script, "--keygen",
        "--priv", priv_path,
        "--pub", pub_path,
        "--emit-header", header_path,
        NULL,
    };
    failed += expect(run_command_quiet(keygen_args) == 0,
                     "mkbootbundle --keygen generates Ed25519 keypair + header");

    struct stat priv_stat;
    failed += expect(stat(priv_path, &priv_stat) == 0
                         && (priv_stat.st_mode & 0777) == 0600,
                     "generated private key has strict mode 0600");

    failed += expect(run_command_quiet(keygen_args) != 0,
                     "mkbootbundle --keygen refuses overwrite without --force");

    char* keygen2_args[] = {
        "python3", script, "keygen",
        "--priv", priv2_path,
        "--pub", pub2_path,
        NULL,
    };
    failed += expect(run_command_quiet(keygen2_args) == 0,
                     "mkbootbundle keygen subcommand generates second keypair");

    char* keygen2_force_args[] = {
        "python3", script, "keygen",
        "--priv", priv2_path,
        "--pub", pub2_path,
        "--force",
        NULL,
    };
    failed += expect(run_command_quiet(keygen2_force_args) == 0,
                     "mkbootbundle keygen --force overwrites existing key files");

    size_t header_size = 0;
    uint8_t* header_bytes = read_file(header_path, &header_size);
    size_t pub_size = 0;
    uint8_t* pub_bytes = read_file(pub_path, &pub_size);
    failed += expect(header_bytes != NULL && pub_bytes != NULL,
                     "read emitted keystore.h and pub.txt");

    uint8_t header_kid[32] = { 0 };
    uint8_t header_pub[32] = { 0 };
    if (header_bytes && pub_bytes) {
        char* header_text = malloc(header_size + 1U);
        char* pub_text = malloc(pub_size + 1U);
        if (header_text && pub_text) {
            memcpy(header_text, header_bytes, header_size);
            header_text[header_size] = '\0';
            memcpy(pub_text, pub_bytes, pub_size);
            pub_text[pub_size] = '\0';

            failed += expect(strstr(header_text, "NevaBootKeyStore") != NULL
                                 && strstr(header_text, "NEVA_BOOT_TRUSTED_KEY_ACTIVE") != NULL,
                             "emitted header defines NevaBootKeyStore");
            failed += expect(parse_c_byte_array_field(header_text, ".key_id",
                                                      header_kid, 32U) == 0
                                 && parse_c_byte_array_field(header_text, ".public_key",
                                                             header_pub, 32U) == 0,
                             "parse key_id and public_key from emitted header");
            uint8_t computed_kid[32];
            boot_bundle_ed25519_key_id(header_pub, computed_kid);
            failed += expect(memcmp(header_kid, computed_kid, 32U) == 0,
                             "emitted header key_id matches C boot_bundle_ed25519_key_id");

            char kid_hex[65];
            for (size_t i = 0; i < 32U; i++) {
                snprintf(kid_hex + 2U * i, 3U, "%02x", header_kid[i]);
            }
            failed += expect(strstr(pub_text, "ed25519:") != NULL
                                 && strstr(pub_text, kid_hex) != NULL,
                             "pub.txt contains ed25519:<b64> and matching hex key_id");
        } else {
            failed += expect(0, "allocate text buffers for pub/header");
        }
        free(header_text);
        free(pub_text);
    }
    free(header_bytes);
    free(pub_bytes);

    static const uint8_t init_blob[] = "NEVA_SIGNED_INIT_FIXTURE_V1";
    static const uint8_t manifest_blob[] = "unit init\n";
    failed += expect(write_file_bytes(init_path, init_blob, sizeof(init_blob) - 1U) == 0
                         && write_file_bytes(manifest_path, manifest_blob,
                                             sizeof(manifest_blob) - 1U) == 0,
                     "write test artifact fixtures");

    char* bad_rb_args[] = {
        "python3", script,
        "--output", bad_rb_path,
        "--sign-key", priv_path,
        "--rollback-index", "0",
        "--artifact", "init", "executable", "required,recovery", init_path,
        NULL,
    };
    failed += expect(run_command_quiet(bad_rb_args) != 0,
                     "mkbootbundle --sign-key rejects --rollback-index 0");

    char* sign_args[] = {
        "python3", script,
        "--output", signed_path,
        "--sign-key", priv_path,
        "--rollback-index", "11",
        "--artifact", "init", "executable", "required,recovery", init_path,
        "--artifact", "manifest.base", "manifest", "required,recovery", manifest_path,
        NULL,
    };
    failed += expect(run_command_quiet(sign_args) == 0,
                     "mkbootbundle --sign-key builds signed external bundle");

    char* verify_ok_args[] = {
        "python3", script, "--verify-pub", pub_path, signed_path, NULL,
    };
    failed += expect(run_command_quiet(verify_ok_args) == 0,
                     "mkbootbundle --verify-pub verifies signed bundle");

    char* verify_wrong_key_args[] = {
        "python3", script, "--verify-pub", pub2_path, signed_path, NULL,
    };
    failed += expect(run_command_quiet(verify_wrong_key_args) != 0,
                     "mkbootbundle --verify-pub rejects wrong public key");

    size_t signed_size = 0;
    uint8_t* signed_bytes = read_file(signed_path, &signed_size);
    failed += expect(signed_bytes != NULL && signed_size > NEVA_BOOT_BUNDLE_HEADER_SIZE,
                     "read mkbootbundle-signed external bundle");
    if (signed_bytes) {
        NevaBootTrustedKey key = { .flags = NEVA_BOOT_TRUSTED_KEY_ACTIVE };
        memcpy(key.key_id, header_kid, 32U);
        memcpy(key.public_key, header_pub, 32U);
        NevaBootKeyStore store = { .keys = &key, .key_count = 1U };
        NevaBootBundleView view;
        failed += expect(boot_bundle_validate(
                             signed_bytes, signed_size, NEVA_BOOT_TRUST_EXTERNAL,
                             11, boot_bundle_verify_ed25519, &store, &view)
                             == NEVA_STATUS_OK
                         && view.rollback_index == 11 && view.artifact_count == 2U,
                         "C boot_bundle_validate + boot_bundle_verify_ed25519 accepts mkbootbundle bundle");

        NevaBootArtifactView artifact;
        failed += expect(boot_bundle_find(&view, "init", 4, &artifact) == NEVA_STATUS_OK
                             && artifact.size == sizeof(init_blob) - 1U
                             && memcmp(artifact.bytes, init_blob, artifact.size) == 0,
                         "find verified init artifact in mkbootbundle signed bundle");

        failed += expect(boot_bundle_validate(
                             signed_bytes, signed_size, NEVA_BOOT_TRUST_EXTERNAL,
                             12, boot_bundle_verify_ed25519, &store, &view)
                             == NEVA_STATUS_ACCESS_DENIED,
                         "C boot_bundle_validate enforces rollback floor on mkbootbundle bundle");

        signed_bytes[signed_size - 1U] ^= 0x01U;
        failed += expect(boot_bundle_validate(
                             signed_bytes, signed_size, NEVA_BOOT_TRUST_EXTERNAL,
                             11, boot_bundle_verify_ed25519, &store, &view)
                             == NEVA_STATUS_ACCESS_DENIED,
                         "C boot_bundle_validate rejects tampered mkbootbundle signature");
        if (write_file_bytes(tampered_path, signed_bytes, signed_size) == 0) {
            char* verify_tampered_args[] = {
                "python3", script, "--verify-pub", pub_path, tampered_path, NULL,
            };
            failed += expect(run_command_quiet(verify_tampered_args) != 0,
                             "mkbootbundle --verify-pub rejects tampered signature");
        }
        free(signed_bytes);
    }

    unlink(priv_path);
    unlink(pub_path);
    unlink(header_path);
    unlink(priv2_path);
    unlink(pub2_path);
    unlink(init_path);
    unlink(manifest_path);
    unlink(signed_path);
    unlink(bad_rb_path);
    unlink(tampered_path);
    rmdir(tmp_dir);
    return failed;
}

int main(int argc, char** argv) {
    if (argc != 3) {
        fprintf(stderr, "usage: %s <embedded> <external>\n", argv[0]);
        return 2;
    }
    int failed = test_embedded(argv[1]) + test_external(argv[2])
        + test_ed25519_rfc8032() + test_external_ed25519_bundle()
        + test_mkbootbundle_ed25519_e2e();
    if (failed) return 1;
    puts("boot_bundle_test: PASS");
    return 0;
}
