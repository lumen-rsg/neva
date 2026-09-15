#include "boot_bundle_format.h"

#include <stdio.h>
#include <stdlib.h>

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
    failed += expect(view.artifact_count == 19 + NEVA_USB_SERVICE, "production artifact count");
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

int main(int argc, char** argv) {
    if (argc != 3) {
        fprintf(stderr, "usage: %s <embedded> <external>\n", argv[0]);
        return 2;
    }
    int failed = test_embedded(argv[1]) + test_external(argv[2]);
    if (failed) return 1;
    puts("boot_bundle_test: PASS");
    return 0;
}
