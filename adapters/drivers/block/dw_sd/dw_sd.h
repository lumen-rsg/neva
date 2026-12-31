#pragma once
#include <stdint.h>

// The host callbacks carry an already-authorized MMIO capability, never a PA.
typedef struct {
    void* context;
    uint32_t (*read)(void*, uint32_t);
    void (*write)(void*, uint32_t, uint32_t);
    uint64_t (*milliseconds)(void*);
    void (*relax)(void*);
    uint64_t sectors;
    uint32_t rca, command, status;
    int failed;
} DwSd;

// Firmware must enable the SD clock (at most 200 MHz), power and pinmux.
// SDHC/SDXC only, SDR, four data lines, PIO; supports 25/50 MHz and multi-block.
int dw_sd_init(DwSd* sd);
int dw_sd_sector(DwSd* sd, uint64_t sector, void* bytes, int write);
int dw_sd_sectors(DwSd* sd, uint64_t sector, uint32_t count, void* bytes,
                  int write);
int dw_sd_flush(DwSd* sd);
int silt_sd_partition(const uint8_t mbr[512], uint64_t card_sectors,
                      uint64_t* start, uint64_t* count);
