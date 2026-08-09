#include "fs_format.h"
#include "net_packet.h"

#include <stdint.h>
#include <stdio.h>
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

static int expect(int condition, const char* message) {
    if (condition) return 0;
    fprintf(stderr, "parser_boundary_test: %s\n", message);
    return 1;
}

int main(void) {
    int failures = 0;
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
    Fat32Geometry fat_geometry;
    failures += expect(fat32_parse_boot_sector(
        fat, sizeof(fat), DEVICE_SECTORS, &fat_geometry) == 0,
        "valid FAT32 geometry rejected");
    failures += expect(fat32_parse_boot_sector(
        fat, sizeof(fat) - 1, DEVICE_SECTORS, &fat_geometry) < 0,
        "truncated FAT32 sector accepted");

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
    Ext4Geometry ext_geometry;
    failures += expect(ext4_parse_superblock(
        ext, sizeof(ext), DEVICE_SECTORS, &ext_geometry) == 0,
        "valid ext4 geometry rejected");
    put_le32(ext + 96, 0x80000040U);
    failures += expect(ext4_parse_superblock(
        ext, sizeof(ext), DEVICE_SECTORS, &ext_geometry) < 0,
        "unsupported ext4 feature accepted");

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
    NevfsGeometry nev_geometry;
    failures += expect(nevfs_parse_superblock(
        nev, sizeof(nev), DEVICE_SECTORS, &nev_geometry) == 0,
        "valid NevFS geometry rejected");
    put_le32(nev + 28, 18);
    failures += expect(nevfs_parse_superblock(
        nev, sizeof(nev), DEVICE_SECTORS, &nev_geometry) < 0,
        "NevFS journal overlap accepted");

    uint8_t frame[42] = {0};
    frame[12] = 0x08;
    frame[13] = 0x00;
    frame[14] = 0x45;
    frame[17] = 28;
    frame[23] = NET_IP_PROTO_UDP;
    frame[35] = 67;
    frame[37] = 68;
    frame[39] = 8;
    NetPacketView packet;
    failures += expect(net_packet_parse(frame, sizeof(frame), &packet) == 0
                       && packet.source_port == 67
                       && packet.destination_port == 68,
                       "valid IPv4/UDP frame rejected");
    failures += expect(net_packet_parse(frame, 14, &packet) < 0,
                       "truncated IPv4 frame accepted");
    frame[39] = 64;
    failures += expect(net_packet_parse(frame, sizeof(frame), &packet) < 0,
                       "out-of-bounds UDP length accepted");

    uint8_t dhcp[244] = {0};
    dhcp[236] = 0x63;
    dhcp[237] = 0x82;
    dhcp[238] = 0x53;
    dhcp[239] = 0x63;
    dhcp[240] = 53;
    dhcp[241] = 1;
    dhcp[242] = 2;
    dhcp[243] = 255;
    uint8_t message_type = 0;
    failures += expect(net_dhcp_message_type(
        dhcp, sizeof(dhcp), &message_type) == 0 && message_type == 2,
        "valid DHCP options rejected");
    dhcp[241] = 8;
    failures += expect(net_dhcp_message_type(
        dhcp, sizeof(dhcp), &message_type) < 0,
        "truncated DHCP option accepted");

    if (failures != 0) return 1;
    puts("parser_boundary_test: PASS");
    return 0;
}
