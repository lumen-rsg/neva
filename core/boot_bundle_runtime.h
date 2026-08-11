#pragma once

#include "object.h"

#include <stddef.h>
#include <stdint.h>

// Validate the linker-owned embedded bundle and construct its typed object.
// The returned object retains immutable kernel-image storage for the lifetime
// of every opened artifact.
NevaObject* boot_bundle_init_embedded(void);

// Trusted kernel-only lookup used to load the fixed init image without VFS or
// a process-visible handle. The pointer remains valid for the kernel lifetime.
int boot_bundle_kernel_artifact(NevaObject* object, const char* name,
                                uint32_t expected_kind,
                                const uint8_t** bytes, size_t* size);

// Negative-path integration probe used only by the dedicated recovery kernel.
int boot_bundle_corruption_self_test(void);
