#include "boot_bundle_format.h"

typedef struct {
    uint32_t state[8];
    uint64_t byte_count;
    uint8_t block[64];
} BootSha256;

static const uint32_t g_sha256_constants[64] = {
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

static uint16_t read_le16(const uint8_t* bytes) {
    return (uint16_t)bytes[0] | (uint16_t)((uint16_t)bytes[1] << 8);
}

static uint32_t read_le32(const uint8_t* bytes) {
    return (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8)
        | ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24);
}

static uint64_t read_le64(const uint8_t* bytes) {
    return (uint64_t)read_le32(bytes)
        | ((uint64_t)read_le32(bytes + 4) << 32);
}

static uint32_t rotate_right(uint32_t value, uint32_t amount) {
    return (value >> amount) | (value << (32U - amount));
}

#define SHA256_ROUND(r_a, r_b, r_c, r_d, r_e, r_f, r_g, r_h, idx)          \
    do {                                                                   \
        uint32_t sum1 = rotate_right((r_e), 6) ^ rotate_right((r_e), 11)   \
            ^ rotate_right((r_e), 25);                                     \
        uint32_t choice = ((r_e) & (r_f)) ^ ((~(r_e)) & (r_g));            \
        uint32_t first = (r_h) + sum1 + choice + g_sha256_constants[(idx)] \
            + words[(idx)];                                                \
        uint32_t sum0 = rotate_right((r_a), 2) ^ rotate_right((r_a), 13)   \
            ^ rotate_right((r_a), 22);                                     \
        uint32_t majority = ((r_a) & (r_b)) ^ ((r_a) & (r_c))              \
            ^ ((r_b) & (r_c));                                             \
        uint32_t second = sum0 + majority;                                 \
        (r_d) += first;                                                    \
        (r_h) = first + second;                                            \
    } while (0)

static void sha256_transform(BootSha256* context, const uint8_t block[64]) {
    uint32_t words[64];
    for (uint32_t index = 0; index < 16; index++) {
        const uint8_t* word = block + index * 4U;
        words[index] = ((uint32_t)word[0] << 24)
            | ((uint32_t)word[1] << 16) | ((uint32_t)word[2] << 8)
            | (uint32_t)word[3];
    }
    for (uint32_t index = 16; index < 64; index++) {
        uint32_t left = words[index - 15];
        uint32_t right = words[index - 2];
        uint32_t sigma0 = rotate_right(left, 7) ^ rotate_right(left, 18)
            ^ (left >> 3);
        uint32_t sigma1 = rotate_right(right, 17) ^ rotate_right(right, 19)
            ^ (right >> 10);
        words[index] = words[index - 16] + sigma0 + words[index - 7]
            + sigma1;
    }

    uint32_t a = context->state[0];
    uint32_t b = context->state[1];
    uint32_t c = context->state[2];
    uint32_t d = context->state[3];
    uint32_t e = context->state[4];
    uint32_t f = context->state[5];
    uint32_t g = context->state[6];
    uint32_t h = context->state[7];
    for (uint32_t index = 0; index < 64; index += 8U) {
        SHA256_ROUND(a, b, c, d, e, f, g, h, index);
        SHA256_ROUND(h, a, b, c, d, e, f, g, index + 1U);
        SHA256_ROUND(g, h, a, b, c, d, e, f, index + 2U);
        SHA256_ROUND(f, g, h, a, b, c, d, e, index + 3U);
        SHA256_ROUND(e, f, g, h, a, b, c, d, index + 4U);
        SHA256_ROUND(d, e, f, g, h, a, b, c, index + 5U);
        SHA256_ROUND(c, d, e, f, g, h, a, b, index + 6U);
        SHA256_ROUND(b, c, d, e, f, g, h, a, index + 7U);
    }

    context->state[0] += a;
    context->state[1] += b;
    context->state[2] += c;
    context->state[3] += d;
    context->state[4] += e;
    context->state[5] += f;
    context->state[6] += g;
    context->state[7] += h;
}

#undef SHA256_ROUND

static void sha256_init(BootSha256* context) {
    context->state[0] = 0x6a09e667U;
    context->state[1] = 0xbb67ae85U;
    context->state[2] = 0x3c6ef372U;
    context->state[3] = 0xa54ff53aU;
    context->state[4] = 0x510e527fU;
    context->state[5] = 0x9b05688cU;
    context->state[6] = 0x1f83d9abU;
    context->state[7] = 0x5be0cd19U;
    context->byte_count = 0;
}

static void sha256_update(BootSha256* context, const uint8_t* bytes,
                          size_t size) {
    size_t block_offset = (size_t)(context->byte_count % 64U);
    context->byte_count += size;
    size_t remaining = size;
    if (block_offset != 0U) {
        size_t take = 64U - block_offset;
        if (take > remaining) take = remaining;
        for (size_t i = 0; i < take; i++) {
            context->block[block_offset + i] = bytes[i];
        }
        bytes += take;
        remaining -= take;
        if (block_offset + take == 64U) {
            sha256_transform(context, context->block);
        }
    }
    while (remaining >= 64U) {
        sha256_transform(context, bytes);
        bytes += 64U;
        remaining -= 64U;
    }
    for (size_t i = 0; i < remaining; i++) {
        context->block[i] = bytes[i];
    }
}

static void sha256_final(BootSha256* context, uint8_t digest[32]) {
    uint64_t bit_count = context->byte_count * 8U;
    size_t block_offset = (size_t)(context->byte_count % 64U);
    context->block[block_offset++] = 0x80U;
    if (block_offset > 56U) {
        while (block_offset < 64U) context->block[block_offset++] = 0;
        sha256_transform(context, context->block);
        block_offset = 0;
    }
    while (block_offset < 56U) context->block[block_offset++] = 0;
    for (uint32_t index = 0; index < 8; index++) {
        context->block[56U + index]
            = (uint8_t)(bit_count >> ((7U - index) * 8U));
    }
    sha256_transform(context, context->block);
    for (uint32_t index = 0; index < 8; index++) {
        digest[index * 4U] = (uint8_t)(context->state[index] >> 24);
        digest[index * 4U + 1U] = (uint8_t)(context->state[index] >> 16);
        digest[index * 4U + 2U] = (uint8_t)(context->state[index] >> 8);
        digest[index * 4U + 3U] = (uint8_t)context->state[index];
    }
}

static void sha256_bytes(const uint8_t* bytes, size_t size,
                         uint8_t digest[32]) {
    BootSha256 context;
    sha256_init(&context);
    sha256_update(&context, bytes, size);
    sha256_final(&context, digest);
}

static int bytes_equal(const uint8_t* left, const uint8_t* right,
                       size_t size) {
    uint8_t difference = 0;
    for (size_t index = 0; index < size; index++) {
        difference |= left[index] ^ right[index];
    }
    return difference == 0;
}

static int bytes_are_zero(const uint8_t* bytes, size_t size) {
    uint8_t value = 0;
    for (size_t index = 0; index < size; index++) value |= bytes[index];
    return value == 0;
}

static int is_name_character(uint8_t byte) {
    return (byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z')
        || (byte >= '0' && byte <= '9') || byte == '.' || byte == '_'
        || byte == '-';
}

static size_t validated_name_length(const uint8_t name[32]) {
    size_t length = 0;
    while (length < 32U && name[length] != 0) {
        if (!is_name_character(name[length])) return 0;
        length++;
    }
    if (length == 0 || length == 32U) return 0;
    if (!bytes_are_zero(name + length, 32U - length)) return 0;
    return length;
}

static int compare_names(const uint8_t left[32], const uint8_t right[32]) {
    for (size_t index = 0; index < 32U; index++) {
        if (left[index] < right[index]) return -1;
        if (left[index] > right[index]) return 1;
    }
    return 0;
}

static uint64_t align_up(uint64_t value) {
    return (value + (NEVA_BOOT_BUNDLE_ALIGNMENT - 1U))
        & ~(uint64_t)(NEVA_BOOT_BUNDLE_ALIGNMENT - 1U);
}

static int range_is_zero(const uint8_t* bytes, uint64_t begin, uint64_t end) {
    if (end < begin) return 0;
    return bytes_are_zero(bytes + (size_t)begin, (size_t)(end - begin));
}

static void descriptor_digest(const uint8_t* bytes, uint32_t artifact_count,
                              uint8_t digest[32]) {
    uint8_t header[NEVA_BOOT_BUNDLE_HEADER_SIZE];
    for (size_t index = 0; index < sizeof(header); index++) {
        header[index] = bytes[index];
    }
    for (size_t index = 64; index < 104; index++) header[index] = 0;

    BootSha256 context;
    sha256_init(&context);
    sha256_update(&context, header, sizeof(header));
    sha256_update(&context, bytes + NEVA_BOOT_BUNDLE_HEADER_SIZE,
                  (size_t)artifact_count * NEVA_BOOT_BUNDLE_ENTRY_SIZE);
    sha256_final(&context, digest);
}

static NevaStatus validate_header(const uint8_t* bytes, size_t size,
                                  NevaBootBundleTrust trust,
                                  uint64_t minimum_rollback_index,
                                  uint32_t* artifact_count,
                                  uint64_t* payload_offset,
                                  uint64_t* signature_offset) {
    if (read_le32(bytes) != NEVA_BOOT_BUNDLE_MAGIC
        || read_le16(bytes + 4) != NEVA_BOOT_BUNDLE_FORMAT_VERSION
        || read_le16(bytes + 6) != NEVA_BOOT_BUNDLE_HEADER_SIZE
        || (read_le32(bytes + 8) & ~NEVA_BOOT_BUNDLE_FLAGS_MASK) != 0
        || read_le32(bytes + 16) != NEVA_BOOT_BUNDLE_ENTRY_SIZE
        || read_le64(bytes + 24) != size
        || read_le64(bytes + 32) != NEVA_BOOT_BUNDLE_HEADER_SIZE
        || read_le32(bytes + 60) != NEVA_BOOT_DIGEST_SHA256
        || read_le64(bytes + 64) == 0
        || !bytes_are_zero(bytes + 112, 16)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }

    *artifact_count = read_le32(bytes + 12);
    if (*artifact_count == 0 || *artifact_count > NEVA_BOOT_ARTIFACT_MAX) {
        return NEVA_STATUS_LIMIT_REACHED;
    }
    uint64_t entries_end = NEVA_BOOT_BUNDLE_HEADER_SIZE
        + (uint64_t)*artifact_count * NEVA_BOOT_BUNDLE_ENTRY_SIZE;
    *payload_offset = read_le64(bytes + 40);
    *signature_offset = read_le64(bytes + 48);
    if (*payload_offset != align_up(entries_end)
        || *signature_offset < *payload_offset || *signature_offset > size
        || !range_is_zero(bytes, entries_end, *payload_offset)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }

    uint32_t flags = read_le32(bytes + 8);
    uint32_t algorithm = read_le32(bytes + 20);
    uint32_t signature_size = read_le32(bytes + 56);
    if (trust == NEVA_BOOT_TRUST_EMBEDDED) {
        if (flags != 0 || algorithm != NEVA_BOOT_SIGNATURE_NONE
            || signature_size != 0 || *signature_offset != size
            || read_le64(bytes + 104) != 0) {
            return NEVA_STATUS_ACCESS_DENIED;
        }
    } else if (trust == NEVA_BOOT_TRUST_EXTERNAL) {
        if (flags != NEVA_BOOT_BUNDLE_FLAG_EXTERNAL
            || algorithm != NEVA_BOOT_SIGNATURE_ED25519
            || signature_size != NEVA_BOOT_BUNDLE_SIGNATURE_SIZE
            || size - *signature_offset != signature_size
            || read_le64(bytes + 104) == 0
            || read_le64(bytes + 104) < minimum_rollback_index) {
            return NEVA_STATUS_ACCESS_DENIED;
        }
    } else {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    return NEVA_STATUS_OK;
}

static NevaStatus validate_entries(const uint8_t* bytes,
                                   uint32_t artifact_count,
                                   uint64_t payload_offset,
                                   uint64_t signature_offset) {
    uint64_t expected_offset = payload_offset;
    const uint8_t* prior_name = NULL;
    for (uint32_t index = 0; index < artifact_count; index++) {
        const uint8_t* entry = bytes + NEVA_BOOT_BUNDLE_HEADER_SIZE
            + (size_t)index * NEVA_BOOT_BUNDLE_ENTRY_SIZE;
        if (validated_name_length(entry) == 0
            || (prior_name && compare_names(prior_name, entry) >= 0)) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        prior_name = entry;

        uint32_t kind = read_le32(entry + 32);
        uint32_t flags = read_le32(entry + 36);
        uint64_t data_offset = read_le64(entry + 40);
        uint64_t data_size = read_le64(entry + 48);
        if (kind < NEVA_BOOT_ARTIFACT_EXECUTABLE
            || kind > NEVA_BOOT_ARTIFACT_DATA
            || (flags & ~NEVA_BOOT_ARTIFACT_FLAGS_MASK) != 0
            || data_size > NEVA_BOOT_ARTIFACT_MAX_BYTES
            || (data_size == 0 && kind != NEVA_BOOT_ARTIFACT_DATA)
            || data_offset != expected_offset
            || data_size > signature_offset - data_offset
            || read_le64(entry + 88) != 0) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }

        uint8_t digest[32];
        sha256_bytes(bytes + (size_t)data_offset, (size_t)data_size, digest);
        if (!bytes_equal(digest, entry + 56, sizeof(digest))) {
            return NEVA_STATUS_IO;
        }
        uint64_t data_end = data_offset + data_size;
        expected_offset = align_up(data_end);
        if (expected_offset > signature_offset
            || !range_is_zero(bytes, data_end, expected_offset)) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
    }
    return expected_offset == signature_offset ? NEVA_STATUS_OK
                                               : NEVA_STATUS_INVALID_ARGUMENT;
}

NevaStatus boot_bundle_validate(const void* data, size_t size,
                                NevaBootBundleTrust trust,
                                uint64_t minimum_rollback_index,
                                NevaBootSignatureVerifier verifier,
                                void* verifier_context,
                                NevaBootBundleView* view) {
    if (!view) return NEVA_STATUS_INVALID_ARGUMENT;
    view->bytes = NULL;
    view->size = 0;
    view->artifact_count = 0;
    view->bundle_id = 0;
    view->rollback_index = 0;
    for (size_t index = 0; index < sizeof(view->descriptor_sha256); index++) {
        view->descriptor_sha256[index] = 0;
    }
    if (!data || size < NEVA_BOOT_BUNDLE_HEADER_SIZE
        || size > NEVA_BOOT_BUNDLE_MAX_BYTES) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }

    const uint8_t* bytes = data;
    uint32_t artifact_count;
    uint64_t payload_offset;
    uint64_t signature_offset;
    NevaStatus status = validate_header(
        bytes, size, trust, minimum_rollback_index, &artifact_count,
        &payload_offset, &signature_offset);
    if (status != NEVA_STATUS_OK) return status;

    status = validate_entries(bytes, artifact_count, payload_offset,
                              signature_offset);
    if (status != NEVA_STATUS_OK) return status;

    uint8_t digest[32];
    descriptor_digest(bytes, artifact_count, digest);
    if (!bytes_equal(digest, bytes + 72, sizeof(digest))
        || read_le64(digest) != read_le64(bytes + 64)) {
        return NEVA_STATUS_IO;
    }

    if (trust == NEVA_BOOT_TRUST_EXTERNAL) {
        const uint8_t* signature = bytes + (size_t)signature_offset;
        if (!verifier || bytes_are_zero(signature, 32)
            || !verifier(verifier_context, signature, digest,
                         signature + 32)) {
            return NEVA_STATUS_ACCESS_DENIED;
        }
    }

    view->bytes = bytes;
    view->size = size;
    view->artifact_count = artifact_count;
    view->bundle_id = read_le64(bytes + 64);
    view->rollback_index = read_le64(bytes + 104);
    for (size_t index = 0; index < sizeof(digest); index++) {
        view->descriptor_sha256[index] = digest[index];
    }
    return NEVA_STATUS_OK;
}

NevaStatus boot_bundle_artifact_at(const NevaBootBundleView* view,
                                   uint32_t index,
                                   NevaBootArtifactView* artifact) {
    if (!view || !view->bytes || !artifact || index >= view->artifact_count) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    const uint8_t* entry = view->bytes + NEVA_BOOT_BUNDLE_HEADER_SIZE
        + (size_t)index * NEVA_BOOT_BUNDLE_ENTRY_SIZE;
    for (size_t offset = 0; offset < sizeof(artifact->name); offset++) {
        artifact->name[offset] = (char)entry[offset];
    }
    artifact->kind = read_le32(entry + 32);
    artifact->flags = read_le32(entry + 36);
    artifact->bytes = view->bytes + (size_t)read_le64(entry + 40);
    artifact->size = (size_t)read_le64(entry + 48);
    for (size_t offset = 0; offset < sizeof(artifact->sha256); offset++) {
        artifact->sha256[offset] = entry[56 + offset];
    }
    return NEVA_STATUS_OK;
}

NevaStatus boot_bundle_find(const NevaBootBundleView* view, const char* name,
                            size_t name_length,
                            NevaBootArtifactView* artifact) {
    if (!view || !view->bytes || !name || !artifact || name_length == 0
        || name_length > NEVA_BOOTSTRAP_NAME_MAX) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    for (size_t index = 0; index < name_length; index++) {
        if (!is_name_character((uint8_t)name[index])) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
    }
    for (uint32_t index = 0; index < view->artifact_count; index++) {
        const uint8_t* entry = view->bytes + NEVA_BOOT_BUNDLE_HEADER_SIZE
            + (size_t)index * NEVA_BOOT_BUNDLE_ENTRY_SIZE;
        size_t entry_length = validated_name_length(entry);
        if (entry_length != name_length) continue;
        uint8_t difference = 0;
        for (size_t offset = 0; offset < name_length; offset++) {
            difference |= entry[offset] ^ (uint8_t)name[offset];
        }
        if (difference == 0) return boot_bundle_artifact_at(view, index, artifact);
    }
    return NEVA_STATUS_NOT_FOUND;
}
