#pragma once

#include "service.h"

#include <stddef.h>
#include <stdint.h>

// Item B immutable boot-bundle wire format. Multi-byte fields are little-endian
// on the wire and must be decoded bytewise before they are trusted.

#define NEVA_BOOT_BUNDLE_FORMAT_VERSION 1U
#define NEVA_BOOT_BUNDLE_MAGIC 0x3142424EU // "NBB1"
#define NEVA_BOOT_BUNDLE_HEADER_SIZE 128U
#define NEVA_BOOT_BUNDLE_ENTRY_SIZE 96U
#define NEVA_BOOT_BUNDLE_SIGNATURE_SIZE 96U
#define NEVA_BOOT_KEY_ID_SIZE 32U
#define NEVA_BOOT_ED25519_PUBLIC_KEY_SIZE 32U
#define NEVA_BOOT_ED25519_SIGNATURE_SIZE 64U

#define NEVA_BOOT_BUNDLE_MAX_BYTES (64U * 1024U * 1024U)
#define NEVA_BOOT_ARTIFACT_MAX_BYTES (16U * 1024U * 1024U)
#define NEVA_BOOT_BUNDLE_ALIGNMENT 16U

#define NEVA_BOOT_BUNDLE_FLAG_EXTERNAL (1U << 0)
#define NEVA_BOOT_BUNDLE_FLAGS_MASK NEVA_BOOT_BUNDLE_FLAG_EXTERNAL

#define NEVA_BOOT_ARTIFACT_FLAG_REQUIRED (1U << 0)
#define NEVA_BOOT_ARTIFACT_FLAG_RECOVERY (1U << 1)
#define NEVA_BOOT_ARTIFACT_FLAGS_MASK \
    (NEVA_BOOT_ARTIFACT_FLAG_REQUIRED | NEVA_BOOT_ARTIFACT_FLAG_RECOVERY)

typedef enum {
    NEVA_BOOT_DIGEST_SHA256 = 1,
} NevaBootDigestAlgorithm;

typedef enum {
    NEVA_BOOT_SIGNATURE_NONE = 0,
    NEVA_BOOT_SIGNATURE_ED25519 = 1,
} NevaBootSignatureAlgorithm;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t header_size;
    uint32_t flags;
    uint32_t artifact_count;
    uint32_t entry_size;
    uint32_t signature_algorithm;
    uint64_t total_size;
    uint64_t entries_offset;
    uint64_t payload_offset;
    uint64_t signature_offset;
    uint32_t signature_size;
    uint32_t digest_algorithm;
    uint64_t bundle_id;
    uint8_t descriptor_sha256[32];
    uint64_t rollback_index;
    uint64_t reserved[2];
} NevaBootBundleHeaderV1;

typedef struct {
    char name[32];
    uint32_t kind;
    uint32_t flags;
    uint64_t data_offset;
    uint64_t data_size;
    uint8_t sha256[32];
    uint64_t reserved;
} NevaBootBundleEntryV1;

typedef struct {
    uint8_t key_id[32];
    uint8_t signature[64];
} NevaBootBundleSignatureV1;

_Static_assert(sizeof(NevaBootBundleHeaderV1) == NEVA_BOOT_BUNDLE_HEADER_SIZE,
               "NevaBootBundleHeaderV1 layout changed");
_Static_assert(offsetof(NevaBootBundleHeaderV1, total_size) == 24,
               "NevaBootBundleHeaderV1 offsets changed");
_Static_assert(offsetof(NevaBootBundleHeaderV1, descriptor_sha256) == 72,
               "NevaBootBundleHeaderV1 digest offset changed");
_Static_assert(sizeof(NevaBootBundleEntryV1) == NEVA_BOOT_BUNDLE_ENTRY_SIZE,
               "NevaBootBundleEntryV1 layout changed");
_Static_assert(offsetof(NevaBootBundleEntryV1, data_offset) == 40,
               "NevaBootBundleEntryV1 offsets changed");
_Static_assert(sizeof(NevaBootBundleSignatureV1)
                   == NEVA_BOOT_BUNDLE_SIGNATURE_SIZE,
               "NevaBootBundleSignatureV1 layout changed");
