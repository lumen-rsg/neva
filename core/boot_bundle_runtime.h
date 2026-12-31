#pragma once

#include "boot_bundle_format.h"
#include "object.h"

#include <stddef.h>
#include <stdint.h>

// Validate the linker-owned embedded bundle and construct its typed object.
// The returned object retains immutable kernel-image storage for the lifetime
// of every opened artifact.
NevaObject* boot_bundle_init_embedded(void);

// Validate an external signed bundle using the kernel Ed25519 verifier, a
// pinned root-of-trust key store, and a monotonic minimum rollback floor.
// The caller must keep the backing storage immutable for the object's lifetime.
NevaObject* boot_bundle_init_external(const void* bytes, size_t size,
                                      const NevaBootKeyStore* key_store,
                                      uint64_t minimum_rollback_index);

// Return the highest external rollback index committed since boot.
uint64_t boot_bundle_rollback_floor(void);

// Trusted kernel-only lookup used to load the fixed init image without VFS or
// a process-visible handle. The pointer remains valid for the kernel lifetime.
int boot_bundle_kernel_artifact(NevaObject* object, const char* name,
                                uint32_t expected_kind,
                                const uint8_t** bytes, size_t* size);

// Negative-path integration probe used only by the dedicated recovery kernel.
int boot_bundle_corruption_self_test(void);

// Borrow an immutable executable while the caller retains this artifact object.
// Rejects other File implementations and non-executable bundle entries.
int boot_bundle_executable_view(NevaObject* object, const void** bytes, uint32_t* size);
