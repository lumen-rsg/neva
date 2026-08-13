#include "console.h"
#include "dtb.h"
#include "psci.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define TEST_BLOB_SIZE 4096U

#define FDT_BEGIN_NODE 1U
#define FDT_END_NODE   2U
#define FDT_PROP       3U
#define FDT_END        9U

typedef struct {
    uint8_t data[TEST_BLOB_SIZE];
    size_t length;
} Buffer;

IConsole* g_console;

void kmsg_write(int level, const char* message) {
    (void)level;
    (void)message;
}

static void put_be32(uint8_t* destination, uint32_t value) {
    destination[0] = (uint8_t)(value >> 24);
    destination[1] = (uint8_t)(value >> 16);
    destination[2] = (uint8_t)(value >> 8);
    destination[3] = (uint8_t)value;
}

static void append_u32(Buffer* buffer, uint32_t value) {
    put_be32(buffer->data + buffer->length, value);
    buffer->length += 4;
}

static void append_bytes(Buffer* buffer, const void* source, size_t length) {
    memcpy(buffer->data + buffer->length, source, length);
    buffer->length += length;
    while ((buffer->length & 3U) != 0) buffer->data[buffer->length++] = 0;
}

static void append_node(Buffer* structure, const char* name) {
    append_u32(structure, FDT_BEGIN_NODE);
    append_bytes(structure, name, strlen(name) + 1);
}

static void append_property(Buffer* structure, uint32_t name_offset,
                            const void* data, uint32_t length) {
    append_u32(structure, FDT_PROP);
    append_u32(structure, length);
    append_u32(structure, name_offset);
    append_bytes(structure, data, length);
}

static void append_string_property(Buffer* structure, uint32_t name_offset,
                                   const char* value) {
    append_property(structure, name_offset, value, (uint32_t)strlen(value) + 1);
}

static size_t build_dtb(uint8_t* blob, int duplicate_cpu, int include_psci_method) {
    static const char strings[] =
        "method\0#address-cells\0reg\0enable-method\0device_type\0interrupts\0";
    enum {
        NAME_METHOD = 0,
        NAME_ADDRESS_CELLS = 7,
        NAME_REG = 22,
        NAME_ENABLE_METHOD = 26,
        NAME_DEVICE_TYPE = 40,
        NAME_INTERRUPTS = 52,
    };

    Buffer structure = {0};
    append_node(&structure, "");
    append_node(&structure, "psci");
    if (include_psci_method) {
        append_string_property(&structure, NAME_METHOD, "hvc");
    }
    append_u32(&structure, FDT_END_NODE);

    append_node(&structure, "virtio_mmio@a000000");
    uint8_t virtio_reg[16] = {0};
    put_be32(virtio_reg + 4, 0x0A000000U);
    put_be32(virtio_reg + 12, 0x200U);
    append_property(&structure, NAME_REG, virtio_reg, sizeof(virtio_reg));
    uint8_t virtio_interrupt[12] = {0};
    put_be32(virtio_interrupt + 4, 16U);
    put_be32(virtio_interrupt + 8, 1U);
    append_property(&structure, NAME_INTERRUPTS, virtio_interrupt,
                    sizeof(virtio_interrupt));
    append_u32(&structure, FDT_END_NODE);

    append_node(&structure, "cpus");
    uint8_t address_cells[4];
    put_be32(address_cells, 2);
    append_property(&structure, NAME_ADDRESS_CELLS, address_cells, 4);
    for (uint32_t cpu = 0; cpu < 4; cpu++) {
        char name[] = "cpu@0";
        name[4] = (char)('0' + cpu);
        append_node(&structure, name);

        uint8_t reg[8] = {0};
        uint32_t affinity = duplicate_cpu && cpu == 3 ? 2 : cpu;
        put_be32(reg + 4, affinity);
        append_property(&structure, NAME_REG, reg, sizeof(reg));
        append_string_property(&structure, NAME_ENABLE_METHOD, "psci");
        append_string_property(&structure, NAME_DEVICE_TYPE, "cpu");
        append_u32(&structure, FDT_END_NODE);
    }
    append_u32(&structure, FDT_END_NODE);
    append_u32(&structure, FDT_END_NODE);
    append_u32(&structure, FDT_END);

    memset(blob, 0, TEST_BLOB_SIZE);
    const uint32_t reserve_offset = 40;
    const uint32_t structure_offset = reserve_offset + 16;
    const uint32_t strings_offset = structure_offset + (uint32_t)structure.length;
    const uint32_t total = strings_offset + sizeof(strings);
    memcpy(blob + structure_offset, structure.data, structure.length);
    memcpy(blob + strings_offset, strings, sizeof(strings));

    put_be32(blob + 0, 0xD00DFEEDU);
    put_be32(blob + 4, total);
    put_be32(blob + 8, structure_offset);
    put_be32(blob + 12, strings_offset);
    put_be32(blob + 16, reserve_offset);
    put_be32(blob + 20, 17);
    put_be32(blob + 24, 16);
    put_be32(blob + 28, 0);
    put_be32(blob + 32, sizeof(strings));
    put_be32(blob + 36, (uint32_t)structure.length);
    return total;
}

static int expect(int condition, const char* message) {
    if (condition) return 0;
    fprintf(stderr, "dtb_test: %s\n", message);
    return 1;
}

int main(void) {
    uint8_t blob[TEST_BLOB_SIZE];
    DtbInfo info;
    int failures = 0;

    size_t total = build_dtb(blob, 0, 1);
    failures += expect(dtb_parse_sized((uintptr_t)blob, total, &info) == 0,
                       "rejected a valid topology");
    failures += expect(info.dtb_size == total && info.cpu_count == 4,
                       "reported incorrect validated bounds or CPU count");
    failures += expect(info.psci_conduit == PSCI_CONDUIT_HVC,
                       "did not parse the PSCI conduit");
    failures += expect(info.cpu_mpidr[3] == 3
                       && info.cpu_enable_method[3] == DTB_CPU_ENABLE_PSCI,
                       "did not preserve CPU affinity and enable method");
    failures += expect(info.virtio_mmio_base == 0x0A000000U
                       && info.virtio_mmio_count == 1
                       && info.virtio_spi_base == 48U,
                       "did not decode the GIC SPI number cell");

    build_dtb(blob, 1, 1);
    failures += expect(dtb_parse((uintptr_t)blob, &info) < 0,
                       "accepted duplicate MPIDR affinity");

    build_dtb(blob, 0, 0);
    failures += expect(dtb_parse((uintptr_t)blob, &info) < 0,
                       "accepted PSCI CPUs without a conduit");

    build_dtb(blob, 0, 1);
    put_be32(blob + 36, UINT32_MAX);
    failures += expect(dtb_parse((uintptr_t)blob, &info) < 0,
                       "accepted an overflowing structure block");

    build_dtb(blob, 0, 1);
    put_be32(blob + 4, 3U * 1024U * 1024U);
    failures += expect(dtb_parse_sized((uintptr_t)blob, sizeof(blob), &info) < 0,
                       "accepted an oversized DTB");

    total = build_dtb(blob, 0, 1);
    failures += expect(dtb_parse_sized((uintptr_t)blob, total - 1, &info) < 0,
                       "accepted a DTB larger than its mapped input");

    if (failures != 0) return 1;
    puts("dtb_test: PASS");
    return 0;
}
