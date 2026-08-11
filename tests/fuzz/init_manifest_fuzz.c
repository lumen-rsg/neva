#include "initd/manifest.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define SEED_SIZE 152U

static InitManifest g_manifest;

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

static void make_seed(uint8_t* bytes) {
    memset(bytes, 0, SEED_SIZE);
    put_le32(bytes, INITD_MANIFEST_MAGIC);
    put_le16(bytes + 4, INITD_MANIFEST_VERSION);
    put_le16(bytes + 6, INITD_MANIFEST_HEADER_SIZE);
    put_le32(bytes + 8, SEED_SIZE);
    put_le16(bytes + 16, 1);
    put_le16(bytes + 24, INITD_MANIFEST_UNIT_SIZE);
    put_le16(bytes + 26, INITD_MANIFEST_EDGE_SIZE);
    put_le16(bytes + 28, INITD_MANIFEST_CAPABILITY_SIZE);
    put_le16(bytes + 30, INITD_MANIFEST_FS_RULE_SIZE);
    put_le32(bytes + 32, 16);
    put_le32(bytes + 36, INITD_MANIFEST_HEADER_SIZE);
    put_le32(bytes + 40, 136);
    put_le32(bytes + 44, 136);
    put_le32(bytes + 48, 136);
    put_le32(bytes + 52, 136);

    uint8_t* unit = bytes + INITD_MANIFEST_HEADER_SIZE;
    put_le32(unit, 1);
    put_le16(unit + 4, 14);
    unit[6] = INIT_UNIT_TARGET;

    uint8_t* strings = bytes + 136;
    memcpy(strings + 1, "default.target", 14);
    put_le32(bytes + 12, init_manifest_crc32(bytes, SEED_SIZE));
}

static void exercise(const uint8_t* data, size_t size) {
    (void)init_manifest_parse(data, size, &g_manifest);
}

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    exercise(data, size);

    uint8_t seed[SEED_SIZE];
    make_seed(seed);
    for (size_t index = 0; index < size; index++) {
        size_t position = 16U + (index * 71U + data[index])
            % (SEED_SIZE - 16U);
        seed[position] ^= data[index];
    }
    put_le32(seed + 12, init_manifest_crc32(seed, sizeof(seed)));
    exercise(seed, sizeof(seed));
    return 0;
}
