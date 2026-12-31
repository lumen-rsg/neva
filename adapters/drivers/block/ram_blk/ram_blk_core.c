#include "ram_blk.h"

#ifdef NEVA_HOST_TEST
#include <string.h>
#else
#include "libneva.h"
#endif

static inline int bitmap_test(const uint64_t* bm, size_t page) {
    return (bm[page >> 6] & (1ULL << (page & 63U))) != 0ULL;
}

static inline void bitmap_set(uint64_t* bm, size_t page) {
    bm[page >> 6] |= (1ULL << (page & 63U));
}

static inline void bitmap_clear(uint64_t* bm, size_t page) {
    bm[page >> 6] &= ~(1ULL << (page & 63U));
}

int neva_ram_blk_init(NevaRamBlk* blk, uint8_t* data, size_t byte_length,
                      uint64_t volume_id) {
    if (!blk || !data || byte_length < 512U || (byte_length % 512U) != 0
        || volume_id == 0) {
        return -1;
    }
    memset(blk, 0, sizeof(*blk));
    blk->data = data;
    blk->sector_count = (uint64_t)(byte_length / 512U);
    blk->volume_id = volume_id;
    blk->reset_generation = 1U;
    blk->backing_file = 0U;
    blk->file_offset = UINT64_MAX;
    return 0;
}

#ifndef NEVA_HOST_TEST
int neva_ram_blk_init_lazy(NevaRamBlk* blk, uint8_t* data,
                           uint32_t backing_file, size_t byte_length,
                           uint64_t volume_id) {
    if (!blk || !data || backing_file == NEVA_INVALID_HANDLE
        || byte_length < 512U || (byte_length % 512U) != 0
        || byte_length > NEVA_RAM_BLK_MAX_BYTES || volume_id == 0) {
        return -1;
    }
    memset(blk, 0, sizeof(*blk));
    blk->data = data;
    blk->sector_count = (uint64_t)(byte_length / 512U);
    blk->volume_id = volume_id;
    blk->reset_generation = 1U;
    blk->backing_file = backing_file;
    blk->file_offset = 0ULL;
    return 0;
}

static int ram_blk_file_read(NevaRamBlk* blk, uint64_t offset,
                             uint8_t* dst, size_t len) {
    if (len == 0U) return 0;
    if (blk->file_offset != offset) {
        uint64_t pos = sys_rpc(blk->backing_file, FILE_RPC_SEEK, offset, 0);
        if (pos != offset) {
            blk->file_offset = UINT64_MAX;
            return -1;
        }
        blk->file_offset = offset;
    }
    size_t done = 0;
    while (done < len) {
        size_t chunk = len - done;
        if (chunk > 65536U) chunk = 65536U;
        uint64_t got = sys_rpc(blk->backing_file, FILE_RPC_READ,
                               (uint64_t)(uintptr_t)(dst + done), chunk);
        if (got == (uint64_t)-1 || got == 0 || got > chunk) {
            blk->file_offset = UINT64_MAX;
            return -1;
        }
        done += (size_t)got;
        blk->file_offset += got;
    }
    return 0;
}
#endif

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
            | NEVA_BLOCK_VOLUME_FLAG_FLUSH
            | NEVA_BLOCK_VOLUME_FLAG_DISCARD,
        .capabilities = NEVA_BLOCK_CAP_READ | NEVA_BLOCK_CAP_WRITE
            | NEVA_BLOCK_CAP_FLUSH | NEVA_BLOCK_CAP_DISCARD
            | NEVA_BLOCK_CAP_QUEUE_RING,
    };
    return 0;
}

static int ram_blk_read_sectors(void* ctx, uint64_t start_sector,
                                uint32_t sector_count, uint8_t* out) {
    NevaRamBlk* blk = (NevaRamBlk*)ctx;
    if (!blk || !blk->data || !out || sector_count == 0
        || start_sector >= blk->sector_count
        || sector_count > blk->sector_count - start_sector) {
        return -1;
    }
    uint64_t byte_off = start_sector * 512ULL;
    size_t total_len = (size_t)sector_count * 512U;
#ifndef NEVA_HOST_TEST
    if (blk->backing_file != NEVA_INVALID_HANDLE) {
        size_t pos = 0;
        while (pos < total_len) {
            uint64_t cur = byte_off + pos;
            size_t page = (size_t)(cur / NEVA_RAM_BLK_PAGE_SIZE);
            int state = bitmap_test(blk->dirty_bitmap, page) ? 1
                : (bitmap_test(blk->zero_bitmap, page) ? 2 : 0);
            size_t run_end = pos + (NEVA_RAM_BLK_PAGE_SIZE
                                    - (size_t)(cur % NEVA_RAM_BLK_PAGE_SIZE));
            if (run_end > total_len) run_end = total_len;
            while (run_end < total_len) {
                size_t next_page = (size_t)((byte_off + run_end)
                                            / NEVA_RAM_BLK_PAGE_SIZE);
                int next_state = bitmap_test(blk->dirty_bitmap, next_page) ? 1
                    : (bitmap_test(blk->zero_bitmap, next_page) ? 2 : 0);
                if (next_state != state) break;
                size_t next_end = run_end + NEVA_RAM_BLK_PAGE_SIZE;
                run_end = next_end < total_len ? next_end : total_len;
            }
            size_t run_len = run_end - pos;
            if (state == 1) {
                memcpy(out + pos, blk->data + cur, run_len);
            } else if (state == 2) {
                memset(out + pos, 0, run_len);
            } else {
                if (ram_blk_file_read(blk, cur, out + pos, run_len) < 0) {
                    return -1;
                }
            }
            pos = run_end;
        }
        return 0;
    }
#endif
    memcpy(out, blk->data + byte_off, total_len);
    return 0;
}

static int ram_blk_write_sectors(void* ctx, uint64_t start_sector,
                                 uint32_t sector_count, const uint8_t* in) {
    NevaRamBlk* blk = (NevaRamBlk*)ctx;
    if (!blk || !blk->data || !in || sector_count == 0
        || start_sector >= blk->sector_count
        || sector_count > blk->sector_count - start_sector) {
        return -1;
    }
    uint64_t byte_off = start_sector * 512ULL;
    size_t total_len = (size_t)sector_count * 512U;
#ifndef NEVA_HOST_TEST
    if (blk->backing_file != NEVA_INVALID_HANDLE) {
        uint64_t image_bytes = blk->sector_count * 512ULL;
        size_t pos = 0;
        while (pos < total_len) {
            uint64_t cur = byte_off + pos;
            size_t page = (size_t)(cur / NEVA_RAM_BLK_PAGE_SIZE);
            size_t page_off = (size_t)(cur % NEVA_RAM_BLK_PAGE_SIZE);
            size_t slice = NEVA_RAM_BLK_PAGE_SIZE - page_off;
            if (slice > total_len - pos) slice = total_len - pos;

            if (!bitmap_test(blk->dirty_bitmap, page)) {
                if (bitmap_test(blk->zero_bitmap, page)) {
                    // Page was discarded before ever being faulted into
                    // blk->data, so its anonymous demand-zero page is clean 0s.
                    bitmap_clear(blk->zero_bitmap, page);
                } else if (page_off != 0U
                           || slice != NEVA_RAM_BLK_PAGE_SIZE) {
                    uint64_t page_base = (uint64_t)page * NEVA_RAM_BLK_PAGE_SIZE;
                    size_t valid_bytes = NEVA_RAM_BLK_PAGE_SIZE;
                    if (page_base + valid_bytes > image_bytes) {
                        valid_bytes = (size_t)(image_bytes - page_base);
                    }
                    if (ram_blk_file_read(blk, page_base,
                                          blk->data + page_base,
                                          valid_bytes) < 0) {
                        return -1;
                    }
                }
                bitmap_set(blk->dirty_bitmap, page);
            }
            memcpy(blk->data + cur, in + pos, slice);
            pos += slice;
        }
        return 0;
    }
#endif
    memcpy(blk->data + byte_off, in, total_len);
    return 0;
}

static int ram_blk_read_sector(void* ctx, uint64_t sector, uint8_t* out_512) {
    return ram_blk_read_sectors(ctx, sector, 1U, out_512);
}

static int ram_blk_write_sector(void* ctx, uint64_t sector,
                                const uint8_t* in_512) {
    return ram_blk_write_sectors(ctx, sector, 1U, in_512);
}

static int ram_blk_discard(void* ctx, uint64_t start_sector,
                           uint64_t sector_count) {
    NevaRamBlk* blk = (NevaRamBlk*)ctx;
    if (!blk || !blk->data || sector_count == 0
        || start_sector >= blk->sector_count
        || sector_count > blk->sector_count - start_sector) {
        return -1;
    }
    uint64_t byte_off = start_sector * 512ULL;
    size_t total_len = (size_t)(sector_count * 512ULL);
#ifndef NEVA_HOST_TEST
    if (blk->backing_file != NEVA_INVALID_HANDLE) {
        uint64_t image_bytes = blk->sector_count * 512ULL;
        size_t pos = 0;
        while (pos < total_len) {
            uint64_t cur = byte_off + pos;
            size_t page = (size_t)(cur / NEVA_RAM_BLK_PAGE_SIZE);
            size_t page_off = (size_t)(cur % NEVA_RAM_BLK_PAGE_SIZE);
            size_t slice = NEVA_RAM_BLK_PAGE_SIZE - page_off;
            if (slice > total_len - pos) slice = total_len - pos;

            if (bitmap_test(blk->dirty_bitmap, page)) {
                memset(blk->data + cur, 0, slice);
            } else if (!bitmap_test(blk->zero_bitmap, page)) {
                if (page_off == 0U && slice == NEVA_RAM_BLK_PAGE_SIZE) {
                    // Full untouched page: record logical zeroes without
                    // faulting or dirtying physical RAM.
                    bitmap_set(blk->zero_bitmap, page);
                } else {
                    uint64_t page_base = (uint64_t)page * NEVA_RAM_BLK_PAGE_SIZE;
                    size_t valid_bytes = NEVA_RAM_BLK_PAGE_SIZE;
                    if (page_base + valid_bytes > image_bytes) {
                        valid_bytes = (size_t)(image_bytes - page_base);
                    }
                    if (ram_blk_file_read(blk, page_base,
                                          blk->data + page_base,
                                          valid_bytes) < 0) {
                        return -1;
                    }
                    memset(blk->data + cur, 0, slice);
                    bitmap_set(blk->dirty_bitmap, page);
                }
            }
            pos += slice;
        }
        return 0;
    }
#endif
    memset(blk->data + byte_off, 0, total_len);
    return 0;
}

static int ram_blk_flush(void* ctx) {
    const NevaRamBlk* blk = (const NevaRamBlk*)ctx;
    return (blk && blk->data && blk->sector_count > 0) ? 0 : -1;
}

static int ram_blk_submit_batch(void* ctx, NevaBlockBatchItem* items,
                                uint32_t count) {
    NevaRamBlk* blk = (NevaRamBlk*)ctx;
    if (!blk || !items || count == 0U) return -1;
    for (uint32_t i = 0; i < count; i++) {
        NevaBlockBatchItem* item = &items[i];
        item->transferred_bytes = 0U;
        if (item->opcode == NEVA_BLOCK_OP_FLUSH) {
            item->status = ram_blk_flush(blk) == 0
                ? NEVA_BLOCK_STATUS_OK : NEVA_BLOCK_STATUS_IO;
        } else if (item->opcode == NEVA_BLOCK_OP_DISCARD) {
            item->status = ram_blk_discard(blk, item->start_sector,
                                           item->sector_count) == 0
                ? NEVA_BLOCK_STATUS_OK : NEVA_BLOCK_STATUS_IO;
        } else if (item->opcode == NEVA_BLOCK_OP_WRITE) {
            if (ram_blk_write_sectors(blk, item->start_sector,
                                      item->sector_count, item->data) == 0) {
                item->status = NEVA_BLOCK_STATUS_OK;
                item->transferred_bytes = item->data_length;
            } else {
                item->status = NEVA_BLOCK_STATUS_IO;
            }
        } else if (item->opcode == NEVA_BLOCK_OP_READ) {
            if (ram_blk_read_sectors(blk, item->start_sector,
                                     item->sector_count, item->data) == 0) {
                item->status = NEVA_BLOCK_STATUS_OK;
                item->transferred_bytes = item->data_length;
            } else {
                item->status = NEVA_BLOCK_STATUS_IO;
            }
        } else {
            item->status = NEVA_BLOCK_STATUS_INVALID;
        }
    }
    return 0;
}

const NevaBlockHwOps g_neva_ram_blk_ops = {
    .query_info = ram_blk_query_info,
    .read_sector = ram_blk_read_sector,
    .write_sector = ram_blk_write_sector,
    .flush = ram_blk_flush,
    .read_sectors = ram_blk_read_sectors,
    .write_sectors = ram_blk_write_sectors,
    .discard = ram_blk_discard,
    .submit_batch = ram_blk_submit_batch,
};
