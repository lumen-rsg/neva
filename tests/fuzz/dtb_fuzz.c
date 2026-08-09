#include "console.h"
#include "dtb.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define FDT_BEGIN_NODE 1U
#define FDT_END_NODE   2U
#define FDT_PROP       3U
#define FDT_END        9U
#define SEED_SIZE      512U

IConsole* g_console;

void kmsg_write(int level, const char* message) {
    (void)level;
    (void)message;
}

static void put_be32(uint8_t* data, uint32_t value) {
    data[0] = (uint8_t)(value >> 24);
    data[1] = (uint8_t)(value >> 16);
    data[2] = (uint8_t)(value >> 8);
    data[3] = (uint8_t)value;
}

static void append_u32(uint8_t* data, size_t* size, uint32_t value) {
    put_be32(data + *size, value);
    *size += 4;
}

static void append_bytes(uint8_t* data, size_t* size,
                         const void* source, size_t length) {
    memcpy(data + *size, source, length);
    *size += length;
    while ((*size & 3U) != 0) data[(*size)++] = 0;
}

static size_t make_seed(uint8_t* blob) {
    static const char strings[] = "#address-cells\0reg\0device_type\0";
    uint8_t structure[256] = {0};
    size_t structure_size = 0;
    append_u32(structure, &structure_size, FDT_BEGIN_NODE);
    append_bytes(structure, &structure_size, "", 1);
    append_u32(structure, &structure_size, FDT_BEGIN_NODE);
    append_bytes(structure, &structure_size, "cpus", 5);
    append_u32(structure, &structure_size, FDT_PROP);
    append_u32(structure, &structure_size, 4);
    append_u32(structure, &structure_size, 0);
    uint8_t cells[4];
    put_be32(cells, 1);
    append_bytes(structure, &structure_size, cells, sizeof(cells));
    append_u32(structure, &structure_size, FDT_BEGIN_NODE);
    append_bytes(structure, &structure_size, "cpu@0", 6);
    append_u32(structure, &structure_size, FDT_PROP);
    append_u32(structure, &structure_size, 4);
    append_u32(structure, &structure_size, 15);
    uint8_t affinity[4] = {0};
    append_bytes(structure, &structure_size, affinity, sizeof(affinity));
    append_u32(structure, &structure_size, FDT_PROP);
    append_u32(structure, &structure_size, 4);
    append_u32(structure, &structure_size, 19);
    append_bytes(structure, &structure_size, "cpu", 4);
    append_u32(structure, &structure_size, FDT_END_NODE);
    append_u32(structure, &structure_size, FDT_END_NODE);
    append_u32(structure, &structure_size, FDT_END_NODE);
    append_u32(structure, &structure_size, FDT_END);

    memset(blob, 0, SEED_SIZE);
    uint32_t reserve_offset = 40;
    uint32_t structure_offset = 56;
    uint32_t strings_offset = structure_offset + (uint32_t)structure_size;
    uint32_t total = strings_offset + sizeof(strings);
    memcpy(blob + structure_offset, structure, structure_size);
    memcpy(blob + strings_offset, strings, sizeof(strings));
    put_be32(blob, 0xD00DFEEDU);
    put_be32(blob + 4, total);
    put_be32(blob + 8, structure_offset);
    put_be32(blob + 12, strings_offset);
    put_be32(blob + 16, reserve_offset);
    put_be32(blob + 20, 17);
    put_be32(blob + 24, 16);
    put_be32(blob + 32, sizeof(strings));
    put_be32(blob + 36, (uint32_t)structure_size);
    return total;
}

static void exercise(const uint8_t* data, size_t size) {
    DtbInfo info;
    (void)dtb_parse_sized((uintptr_t)data, size, &info);
}

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    exercise(data, size);
    uint8_t seed[SEED_SIZE];
    size_t seed_size = make_seed(seed);
    for (size_t i = 0; i < size; i++) {
        size_t position = (i * 67U + data[i]) % seed_size;
        seed[position] ^= data[i];
    }
    exercise(seed, seed_size);
    return 0;
}
