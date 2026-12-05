#pragma once

#include "block_port/block_port.h"

#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint8_t* data;
    uint64_t sector_count;
    uint64_t volume_id;
    uint32_t reset_generation;
} NevaRamBlk;

int neva_ram_blk_init(NevaRamBlk* blk, uint8_t* data, size_t byte_length,
                      uint64_t volume_id);

extern const NevaBlockHwOps g_neva_ram_blk_ops;
