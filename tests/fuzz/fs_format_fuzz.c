#include "fs_format.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define DEVICE_SECTORS 65536U

static void put_le16(uint8_t* data, uint16_t value) {
    data[0] = (uint8_t)value;
    data[1] = (uint8_t)(value >> 8);
}

static void put_le32(uint8_t* data, uint32_t value) {
    data[0] = (uint8_t)value;
    data[1] = (uint8_t)(value >> 8);
    data[2] = (uint8_t)(value >> 16);
    data[3] = (uint8_t)(value >> 24);
}

static void mutate(uint8_t* seed, size_t seed_size,
                   const uint8_t* data, size_t size) {
    for (size_t i = 0; i < size; i++) {
        size_t position = (i * 97U + data[i]) % seed_size;
        seed[position] ^= data[i];
    }
}

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    Fat32Geometry fat_geometry;
    Ext4Geometry ext_geometry;
    NevfsGeometry nev_geometry;
    (void)fat32_parse_boot_sector(data, size, DEVICE_SECTORS, &fat_geometry);
    (void)ext4_parse_superblock(data, size, DEVICE_SECTORS, &ext_geometry);
    (void)nevfs_parse_superblock(data, size, DEVICE_SECTORS, &nev_geometry);

    uint8_t fat[512] = {0};
    put_le16(fat + 11, 512);
    fat[13] = 1;
    put_le16(fat + 14, 32);
    fat[16] = 1;
    put_le32(fat + 32, 2048);
    put_le32(fat + 36, 16);
    put_le32(fat + 44, 2);
    memcpy(fat + 82, "FAT32", 5);
    put_le16(fat + 510, 0xAA55);
    mutate(fat, sizeof(fat), data, size);
    (void)fat32_parse_boot_sector(fat, sizeof(fat), DEVICE_SECTORS, &fat_geometry);

    uint8_t ext[1024] = {0};
    put_le32(ext, 16);
    put_le32(ext + 4, 1024);
    put_le32(ext + 20, 1);
    put_le32(ext + 32, 1024);
    put_le32(ext + 40, 16);
    put_le16(ext + 56, 0xEF53);
    put_le16(ext + 58, 1);
    put_le16(ext + 88, 256);
    put_le32(ext + 96, 0x40);
    mutate(ext, sizeof(ext), data, size);
    (void)ext4_parse_superblock(ext, sizeof(ext), DEVICE_SECTORS, &ext_geometry);

    uint8_t nev[256] = {0};
    put_le32(nev, 0x4E564653);
    put_le32(nev + 4, 1);
    put_le32(nev + 8, 4096);
    put_le32(nev + 12, 2048);
    put_le32(nev + 16, 2048);
    put_le32(nev + 28, 19);
    put_le32(nev + 32, 8192);
    put_le32(nev + 36, 2048);
    put_le32(nev + 40, 128);
    mutate(nev, sizeof(nev), data, size);
    (void)nevfs_parse_superblock(nev, sizeof(nev), DEVICE_SECTORS, &nev_geometry);
    return 0;
}
