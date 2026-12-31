#pragma once

#include "block_port/block_port.h"

#include <stddef.h>
#include <stdint.h>

#define NEVA_RAM_BLK_PAGE_SIZE 4096U
#define NEVA_RAM_BLK_MAX_BYTES (16U * 1024U * 1024U)
#define NEVA_RAM_BLK_MAX_PAGES (NEVA_RAM_BLK_MAX_BYTES / NEVA_RAM_BLK_PAGE_SIZE)
#define NEVA_RAM_BLK_BITMAP_WORDS (NEVA_RAM_BLK_MAX_PAGES / 64U)

typedef struct {
    uint8_t* data;
    uint64_t sector_count;
    uint64_t volume_id;
    uint32_t reset_generation;
    uint32_t backing_file;
    uint64_t file_offset;
    uint64_t dirty_bitmap[NEVA_RAM_BLK_BITMAP_WORDS];
    uint64_t zero_bitmap[NEVA_RAM_BLK_BITMAP_WORDS];
} NevaRamBlk;

int neva_ram_blk_init(NevaRamBlk* blk, uint8_t* data, size_t byte_length,
                      uint64_t volume_id);

#ifndef NEVA_HOST_TEST
int neva_ram_blk_init_lazy(NevaRamBlk* blk, uint8_t* data,
                           uint32_t backing_file, size_t byte_length,
                           uint64_t volume_id);
#endif

extern const NevaBlockHwOps g_neva_ram_blk_ops;
