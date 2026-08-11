#pragma once

#include "boot_bundle.h"

#include <stddef.h>
#include <stdint.h>

typedef enum {
    NEVA_BOOT_TRUST_EMBEDDED = 1,
    NEVA_BOOT_TRUST_EXTERNAL = 2,
} NevaBootBundleTrust;

typedef int (*NevaBootSignatureVerifier)(
    void* context, const uint8_t key_id[32],
    const uint8_t descriptor_sha256[32], const uint8_t signature[64]);

typedef struct {
    const uint8_t* bytes;
    size_t size;
    uint32_t artifact_count;
    uint64_t bundle_id;
    uint64_t rollback_index;
    uint8_t descriptor_sha256[32];
} NevaBootBundleView;

typedef struct {
    char name[32];
    const uint8_t* bytes;
    size_t size;
    uint32_t kind;
    uint32_t flags;
    uint8_t sha256[32];
} NevaBootArtifactView;

NevaStatus boot_bundle_validate(const void* bytes, size_t size,
                                NevaBootBundleTrust trust,
                                uint64_t minimum_rollback_index,
                                NevaBootSignatureVerifier verifier,
                                void* verifier_context,
                                NevaBootBundleView* view);
NevaStatus boot_bundle_artifact_at(const NevaBootBundleView* view,
                                   uint32_t index,
                                   NevaBootArtifactView* artifact);
NevaStatus boot_bundle_find(const NevaBootBundleView* view, const char* name,
                            size_t name_length,
                            NevaBootArtifactView* artifact);
