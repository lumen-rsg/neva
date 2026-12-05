#include "console.h"
#include "dtb.h"
#include "arch/arm64/psci.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define TEST_BLOB_SIZE 4096U

#define FDT_BEGIN_NODE 1U
#define FDT_END_NODE   2U
#define FDT_PROP       3U
#define FDT_END        9U

static int g_memory_case;
static uint32_t g_test_interrupt_cells = 4;
static uint32_t g_test_timer_parent = 1;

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
        "method\0#address-cells\0reg\0enable-method\0device_type\0interrupts\0"
        "model\0compatible\0stdout-path\0#size-cells\0#interrupt-cells\0phandle\0interrupt-parent\0status\0ranges\0size\0";
    enum {
        NAME_METHOD = 0,
        NAME_ADDRESS_CELLS = 7,
        NAME_REG = 22,
        NAME_ENABLE_METHOD = 26,
        NAME_DEVICE_TYPE = 40,
        NAME_INTERRUPTS = 52,
        NAME_MODEL = 63,
        NAME_COMPATIBLE = 69,
        NAME_STDOUT_PATH = 80,
        NAME_SIZE_CELLS = 92,
        NAME_INTERRUPT_CELLS = 104,
        NAME_PHANDLE = 121,
        NAME_INTERRUPT_PARENT = 129,
        NAME_STATUS = 146, NAME_RANGES = 153, NAME_SIZE = 160,
    };

    Buffer structure = {0};
    append_node(&structure, "");
    append_string_property(&structure, NAME_MODEL, "Xunlong Orange Pi 5 Ultra");
    const char compatible[] = "xunlong,orangepi-5-ultra\0rockchip,rk3588";
    append_property(&structure, NAME_COMPATIBLE, compatible, sizeof(compatible));
    uint8_t cells[4];
    put_be32(cells, 2);
    append_property(&structure, NAME_ADDRESS_CELLS, cells, 4);
    append_property(&structure, NAME_SIZE_CELLS, cells, 4);
    put_be32(cells, 1);
    append_property(&structure, NAME_INTERRUPT_PARENT, cells, 4);
    append_node(&structure, "memory@200000");
    uint8_t ram[32] = {0};
    put_be32(ram + 4, 0x200000);
    put_be32(ram + 12, 0xefe00000);
    put_be32(ram + 16, 4);
    put_be32(ram + 24, 2);
    append_property(&structure, NAME_REG, ram, g_memory_case == 1 ? 31 : sizeof(ram));
    append_string_property(&structure, NAME_DEVICE_TYPE, "memory");
    if (g_memory_case == 2) append_string_property(&structure, NAME_STATUS, "disabled");
    append_u32(&structure, FDT_END_NODE);
    append_node(&structure, "reserved-memory");
    put_be32(cells, 2);
    append_property(&structure, NAME_ADDRESS_CELLS, cells, 4);
    append_property(&structure, NAME_SIZE_CELLS, cells, 4);
    if (g_memory_case != 3) append_property(&structure, NAME_RANGES, cells, 0);
    append_node(&structure, "firmware@300000");
    uint8_t reservation[16] = {0};
    put_be32(reservation + 4, 0x300000);
    put_be32(reservation + 12, 0x1800);
    if (g_memory_case == 4 || g_memory_case == 5) {
        append_property(&structure, NAME_SIZE, reservation + 8, 8);
        if (g_memory_case == 5) append_string_property(&structure, NAME_STATUS, "disabled");
    } else append_property(&structure, NAME_REG, reservation, sizeof(reservation));
    append_u32(&structure, FDT_END_NODE);
    append_u32(&structure, FDT_END_NODE);
    append_node(&structure, "chosen");
    append_string_property(&structure, NAME_STDOUT_PATH, "serial2:1500000n8");
    append_u32(&structure, FDT_END_NODE);
    append_node(&structure, "psci");
    if (include_psci_method) {
        append_string_property(&structure, NAME_METHOD, "hvc");
    }
    append_u32(&structure, FDT_END_NODE);

    // Timer before the controller and reg before compatible exercise order independence.
    append_node(&structure, "timer");
    append_string_property(&structure, NAME_COMPATIBLE, "arm,armv8-timer");
    uint8_t timer_interrupts[32] = {0};
    for (uint32_t i = 0; i < 2; i++) {
        uint32_t offset = i * g_test_interrupt_cells * 4;
        put_be32(timer_interrupts + offset, 1);
        put_be32(timer_interrupts + offset + 4, 13 + i);
        put_be32(timer_interrupts + offset + 8, 4);
    }
    append_property(&structure, NAME_INTERRUPTS, timer_interrupts, g_test_interrupt_cells * 8);
    put_be32(cells, g_test_timer_parent);
    append_property(&structure, NAME_INTERRUPT_PARENT, cells, 4);
    append_u32(&structure, FDT_END_NODE);
    append_node(&structure, "interrupt-controller@fe600000");
    uint8_t gic_reg[32] = {0};
    put_be32(gic_reg + 4, 0xFE600000);
    put_be32(gic_reg + 12, 0x10000);
    put_be32(gic_reg + 20, 0xFE680000);
    put_be32(gic_reg + 28, 0x100000);
    append_property(&structure, NAME_REG, gic_reg, sizeof(gic_reg));
    append_string_property(&structure, NAME_COMPATIBLE, "arm,gic-v3");
    put_be32(cells, g_test_interrupt_cells);
    append_property(&structure, NAME_INTERRUPT_CELLS, cells, 4);
    put_be32(cells, 1);
    append_property(&structure, NAME_PHANDLE, cells, 4);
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
    const uint32_t structure_offset = reserve_offset + 32;
    const uint32_t strings_offset = structure_offset + (uint32_t)structure.length;
    const uint32_t total = strings_offset + sizeof(strings);
    put_be32(blob + reserve_offset + 4, 0x400000);
    put_be32(blob + reserve_offset + 12, 0x2000);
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
    failures += expect(strcmp(info.model, "Xunlong Orange Pi 5 Ultra") == 0
                       && strcmp(info.primary_compatible, "xunlong,orangepi-5-ultra") == 0
                       && strcmp(info.stdout_path, "serial2:1500000n8") == 0,
                       "did not preserve root identity, first compatible and chosen stdout");
    failures += expect(info.cpu_mpidr[3] == 3
                       && info.cpu_enable_method[3] == DTB_CPU_ENABLE_PSCI,
                       "did not preserve CPU affinity and enable method");
    failures += expect(info.virtio_mmio_base == 0x0A000000U
                       && info.virtio_mmio_count == 1
                       && info.virtio_spi_base == 48U,
                       "did not decode the GIC SPI number cell");
    failures += expect(info.gicd_base == 0xFE600000 && info.gicd_size == 0x10000
                       && info.gicr_base == 0xFE680000 && info.gicr_size == 0x100000
                       && info.timer_intid == 30, "did not decode root GICv3 and four-cell timer PPI");

    // The first root property is model; do not scan past its declared bounds.
    uint32_t structure_offset = 72;
    blob[structure_offset + 20 + sizeof("Xunlong Orange Pi 5 Ultra") - 1] = 'x';
    failures += expect(dtb_parse_sized((uintptr_t)blob, total, &info) < 0,
                       "accepted an unterminated model property");
    g_test_interrupt_cells = 3;
    total = build_dtb(blob, 0, 1);
    failures += expect(dtb_parse_sized((uintptr_t)blob, total, &info) == 0
                       && info.timer_intid == 30, "rejected three-cell timer PPI");
    g_test_timer_parent = 2;
    total = build_dtb(blob, 0, 1);
    failures += expect(dtb_parse_sized((uintptr_t)blob, total, &info) < 0,
                       "accepted timer attached to a different controller");
    g_test_timer_parent = 1;
    g_test_interrupt_cells = 4;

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

    BootMemoryMap memory;
    total = build_dtb(blob, 0, 1);
    failures += expect(dtb_parse_memory((uintptr_t)blob, total, &info, &memory) == 0
        && memory.bank_count == 2 && memory.banks[1].base == 0x400000000
        && memory.banks[1].size == 0x200000000 && memory.reserved_count == 2
        && memory.reserved[0].base == 0x400000 && memory.reserved[1].size == 0x1800,
        "lost high RAM tuple or reservation source");
    for (g_memory_case = 1; g_memory_case <= 5; g_memory_case++) {
        total = build_dtb(blob, 0, 1);
        int result = dtb_parse_memory((uintptr_t)blob, total, &info, &memory);
        if (g_memory_case == 2) failures += expect(result == 0 && !memory.bank_count,
                                                  "allocated disabled RAM");
        else if (g_memory_case == 5) failures += expect(result == 0 && memory.reserved_count == 1,
                                                       "rejected disabled dynamic reservation");
        else failures += expect(result < 0 && !memory.bank_count && !memory.reserved_count,
                                "accepted malformed or unsupported memory map");
    }
    g_memory_case = 0;
    total = build_dtb(blob, 0, 1);
    memset(blob + 40, 0xff, 8);
    failures += expect(dtb_parse_memory((uintptr_t)blob, total, &info, &memory) < 0,
                       "accepted overflowing firmware reservation");
    if (failures != 0) return 1;
    puts("dtb_test: PASS");
    return 0;
}
