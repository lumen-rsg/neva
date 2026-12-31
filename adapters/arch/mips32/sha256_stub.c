#include "arch_sha256.h"

size_t arch_sha256_transform_blocks(uint32_t state[8],
                                    const uint8_t* blocks,
                                    size_t block_count) {
    (void)state;
    (void)blocks;
    (void)block_count;
    return 0U;
}
