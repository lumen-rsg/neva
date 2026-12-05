#include "ram_blk.h"

#ifdef NEVA_HOST_TEST
#include <string.h>
#else
#include "libneva.h"
#endif

int neva_ram_blk_init(NevaRamBlk* blk, uint8_t* data, size_t byte_length,
                      uint64_t volume_id) {
    if (!blk || !data || byte_length < 512U || (byte_length % 512U) != 0
        || volume_id == 0) {
        return -1;
    }
    blk->data = data;
    blk->sector_count = (uint64_t)(byte_length / 512U);
    blk->volume_id = volume_id;
    blk->reset_generation = 1U;
    return 0;
}

static int ram_blk_query_info(void* ctx, NevaBlockHwInfo* out) {
    const NevaRamBlk* blk = (const NevaRamBlk*)ctx;
    if (!blk || !out || blk->sector_count == 0) return -1;
    *out = (NevaBlockHwInfo){
        .volume_id = blk->volume_id,
        .sector_count = blk->sector_count,
        .logical_block_size = 512U,
        .physical_block_size = 512U,
        .reset_generation = blk->reset_generation,
        .volume_flags = NEVA_BLOCK_VOLUME_FLAG_READ
            | NEVA_BLOCK_VOLUME_FLAG_WRITE
            | NEVA_BLOCK_VOLUME_FLAG_FLUSH,
        .capabilities = NEVA_BLOCK_CAP_READ | NEVA_BLOCK_CAP_WRITE
            | NEVA_BLOCK_CAP_FLUSH | NEVA_BLOCK_CAP_QUEUE_RING,
    };
    return 0;
}

static int ram_blk_read_sector(void* ctx, uint64_t sector, uint8_t* out_512) {
    const NevaRamBlk* blk = (const NevaRamBlk*)ctx;
    if (!blk || !blk->data || !out_512 || sector >= blk->sector_count) {
        return -1;
    }
    memcpy(out_512, blk->data + sector * 512U, 512U);
    return 0;
}

static int ram_blk_write_sector(void* ctx, uint64_t sector,
                                const uint8_t* in_512) {
    NevaRamBlk* blk = (NevaRamBlk*)ctx;
    if (!blk || !blk->data || !in_512 || sector >= blk->sector_count) {
        return -1;
    }
    memcpy(blk->data + sector * 512U, in_512, 512U);
    return 0;
}

static int ram_blk_flush(void* ctx) {
    const NevaRamBlk* blk = (const NevaRamBlk*)ctx;
    return (blk && blk->data && blk->sector_count > 0) ? 0 : -1;
}

const NevaBlockHwOps g_neva_ram_blk_ops = {
    .query_info = ram_blk_query_info,
    .read_sector = ram_blk_read_sector,
    .write_sector = ram_blk_write_sector,
    .flush = ram_blk_flush,
};
