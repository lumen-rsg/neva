#pragma once

#include <stddef.h>
#include <stdint.h>

// Architecture-neutral hook for hardware-accelerated SHA-256 block compression.
// Updates the 8-word big-endian SHA-256 state across up to `block_count`
// contiguous 64-byte input blocks.
//
// Returns the number of 64-byte blocks processed (0 when no hardware
// implementation is available on the current CPU, signalling the caller to
// fall back to portable C).
size_t arch_sha256_transform_blocks(uint32_t state[8],
                                    const uint8_t* blocks,
                                    size_t block_count);
