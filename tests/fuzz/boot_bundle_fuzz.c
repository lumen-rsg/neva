#include "boot_bundle_format.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define SEED_SIZE 224U

static void put_le16(uint8_t* bytes, uint16_t value) {
    bytes[0] = (uint8_t)value;
    bytes[1] = (uint8_t)(value >> 8);
}

static void put_le32(uint8_t* bytes, uint32_t value) {
    bytes[0] = (uint8_t)value;
    bytes[1] = (uint8_t)(value >> 8);
    bytes[2] = (uint8_t)(value >> 16);
    bytes[3] = (uint8_t)(value >> 24);
}

static void put_le64(uint8_t* bytes, uint64_t value) {
    put_le32(bytes, (uint32_t)value);
    put_le32(bytes + 4, (uint32_t)(value >> 32));
}

static void make_seed(uint8_t bytes[SEED_SIZE]) {
    static const uint8_t descriptor_digest[32] = {
        0xdb, 0x46, 0xcd, 0xbd, 0xe4, 0xad, 0xd5, 0x53,
        0x6e, 0x77, 0xa6, 0xd3, 0x01, 0x56, 0x50, 0x5c,
        0x03, 0x46, 0x31, 0x0e, 0x5c, 0xd8, 0x33, 0xed,
        0x9c, 0xd9, 0x98, 0xc5, 0x12, 0xae, 0x4c, 0xfb,
    };
    static const uint8_t empty_digest[32] = {
        0xe3, 0xb0, 0xc4, 0x42, 0x98, 0xfc, 0x1c, 0x14,
        0x9a, 0xfb, 0xf4, 0xc8, 0x99, 0x6f, 0xb9, 0x24,
        0x27, 0xae, 0x41, 0xe4, 0x64, 0x9b, 0x93, 0x4c,
        0xa4, 0x95, 0x99, 0x1b, 0x78, 0x52, 0xb8, 0x55,
    };
    memset(bytes, 0, SEED_SIZE);
    put_le32(bytes, NEVA_BOOT_BUNDLE_MAGIC);
    put_le16(bytes + 4, NEVA_BOOT_BUNDLE_FORMAT_VERSION);
    put_le16(bytes + 6, NEVA_BOOT_BUNDLE_HEADER_SIZE);
    put_le32(bytes + 12, 1);
    put_le32(bytes + 16, NEVA_BOOT_BUNDLE_ENTRY_SIZE);
    put_le64(bytes + 24, SEED_SIZE);
    put_le64(bytes + 32, NEVA_BOOT_BUNDLE_HEADER_SIZE);
    put_le64(bytes + 40, SEED_SIZE);
    put_le64(bytes + 48, SEED_SIZE);
    put_le32(bytes + 60, NEVA_BOOT_DIGEST_SHA256);
    memcpy(bytes + 64, descriptor_digest, 8);
    memcpy(bytes + 72, descriptor_digest, sizeof(descriptor_digest));

    uint8_t* entry = bytes + NEVA_BOOT_BUNDLE_HEADER_SIZE;
    memcpy(entry, "seed", 4);
    put_le32(entry + 32, NEVA_BOOT_ARTIFACT_DATA);
    put_le64(entry + 40, SEED_SIZE);
    memcpy(entry + 56, empty_digest, sizeof(empty_digest));
}

static void exercise(const uint8_t* data, size_t size) {
    NevaBootBundleView view;
    if (boot_bundle_validate(data, size, NEVA_BOOT_TRUST_EMBEDDED, 0,
                             NULL, NULL, &view) == NEVA_STATUS_OK) {
        NevaBootArtifactView artifact;
        for (uint32_t index = 0; index < view.artifact_count; index++) {
            (void)boot_bundle_artifact_at(&view, index, &artifact);
        }
        (void)boot_bundle_find(&view, "seed", 4, &artifact);
    }
    (void)boot_bundle_validate(data, size, NEVA_BOOT_TRUST_EXTERNAL, 0,
                               NULL, NULL, &view);
}

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    exercise(data, size);

    uint8_t seed[SEED_SIZE];
    make_seed(seed);
    exercise(seed, sizeof(seed));
    for (size_t index = 0; index < size; index++) {
        size_t position = (index * 83U + data[index]) % sizeof(seed);
        seed[position] ^= data[index];
    }
    exercise(seed, sizeof(seed));
    return 0;
}
