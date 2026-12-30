//
// Minimal, bounded FDT parser for Neva hardware discovery.
//

#include "dtb.h"
#include "debug.h"
#include "arch/arm64/psci.h"

#include <stddef.h>
#include <stdint.h>

#define FDT_BEGIN_NODE 1U
#define FDT_END_NODE   2U
#define FDT_PROP       3U
#define FDT_NOP        4U
#define FDT_END        9U

#define FDT_HEADER_SIZE 40U
#define FDT_MAX_SIZE    (2U * 1024U * 1024U)
#define FDT_MAX_DEPTH   32U
#define FDT_VERSION     17U
#define MPIDR_AFFINITY_MASK 0x000000FF00FFFFFFULL

typedef struct {
    uint32_t magic;
    uint32_t totalsize;
    uint32_t off_dt_struct;
    uint32_t off_dt_strings;
    uint32_t off_mem_rsvmap;
    uint32_t version;
    uint32_t last_comp_version;
    uint32_t boot_cpuid_phys;
    uint32_t size_dt_strings;
    uint32_t size_dt_struct;
} FdtHeader;

typedef struct {
    const char* name;
    size_t name_length;
    int is_reserved;
    uint32_t address_cells, size_cells;
    int empty_ranges;
    int memory_type;
    int is_psci;
    int is_cpus;
    int is_cpu;
    int cpu_enabled;
    int cpu_has_device_type;
    int cpu_has_reg;
    uint64_t cpu_mpidr;
    DtbCpuEnableMethod cpu_enable_method;
    int is_gic_v3;
    int is_arch_timer;
    int is_smmu_v3;
    const uint8_t* reg_data;
    uint32_t reg_length;
    const uint8_t* interrupts;
    uint32_t interrupts_length;
    uint32_t interrupt_cells;
    uint32_t phandle;
    uint32_t interrupt_parent;
    int resource_disabled;
} NodeState;

static uint32_t be32(const void* pointer) {
    const uint8_t* bytes = pointer;
    return ((uint32_t)bytes[0] << 24) | ((uint32_t)bytes[1] << 16)
        | ((uint32_t)bytes[2] << 8) | bytes[3];
}

static uint64_t be64(const void* pointer) {
    return ((uint64_t)be32(pointer) << 32)
        | be32((const uint8_t*)pointer + 4);
}

static int range_valid(uint32_t offset, uint32_t length, uint32_t total) {
    return offset <= total && length <= total - offset;
}

static int ranges_overlap(uint32_t first_offset, uint32_t first_length,
                          uint32_t second_offset, uint32_t second_length) {
    return first_offset < second_offset + second_length
        && second_offset < first_offset + first_length;
}

static int bounded_string_length(const uint8_t* string, size_t available,
                                 size_t* length) {
    for (size_t i = 0; i < available; i++) {
        if (string[i] == '\0') {
            *length = i;
            return 0;
        }
    }
    return -1;
}

static int string_equals(const char* string, size_t length, const char* expected) {
    size_t index = 0;
    while (expected[index] != '\0') {
        if (index >= length || string[index] != expected[index]) return 0;
        index++;
    }
    return index == length;
}

static int node_name_matches(const NodeState* node, const char* prefix) {
    size_t index = 0;
    while (prefix[index] != '\0') {
        if (index >= node->name_length || node->name[index] != prefix[index]) return 0;
        index++;
    }
    return index == node->name_length || node->name[index] == '@';
}

static int property_string_equals(const uint8_t* data, uint32_t length,
                                  const char* expected) {
    size_t string_length;
    if (bounded_string_length(data, length, &string_length) < 0
        || string_length + 1 != length) {
        return 0;
    }
    return string_equals((const char*)data, string_length, expected);
}

static int copy_property_string(char* destination, size_t capacity,
                                 const uint8_t* data, uint32_t length) {
    size_t string_length;
    if (bounded_string_length(data, length, &string_length) < 0) return -1;
    size_t copied = string_length < capacity - 1 ? string_length : capacity - 1;
    for (size_t i = 0; i < copied; i++) destination[i] = (char)data[i];
    destination[copied] = '\0';
    return 0;
}

static int string_list_contains(const uint8_t* data, uint32_t length, const char* value) {
    uint32_t position = 0;
    while (position < length) {
        size_t item_length;
        if (bounded_string_length(data + position, length - position, &item_length) < 0) return 0;
        if (string_equals((const char*)data + position, item_length, value)) return 1;
        position += (uint32_t)item_length + 1;
    }
    return 0;
}

static int add_cpu(DtbInfo* info, const NodeState* node) {
    if (!node->cpu_enabled) return 0;
    if (!node->cpu_has_device_type || !node->cpu_has_reg
        || (node->cpu_mpidr & ~MPIDR_AFFINITY_MASK) != 0
        || info->cpu_count >= DTB_MAX_CPUS) {
        return -1;
    }

    for (uint32_t i = 0; i < info->cpu_count; i++) {
        if (info->cpu_mpidr[i] == node->cpu_mpidr) return -1;
    }

    uint32_t slot = info->cpu_count++;
    info->cpu_mpidr[slot] = node->cpu_mpidr;
    info->cpu_enable_method[slot] = node->cpu_enable_method;
    return 0;
}

static int validate_reservation_map(const uint8_t* blob, uint32_t offset,
                                    uint32_t total, uint32_t* map_size) {
    if ((offset & 7U) != 0 || !range_valid(offset, 16, total)) return -1;

    uint32_t position = offset;
    while (range_valid(position, 16, total)) {
        uint64_t address = be64(blob + position);
        uint64_t size = be64(blob + position + 8);
        position += 16;
        if (address == 0 && size == 0) {
            *map_size = position - offset;
            return 0;
        }
    }
    return -1;
}

static int memory_reg(BootMemoryMap* map, const NodeState* node, uint32_t ac, uint32_t sc, int reserved) {
    if ((ac != 1 && ac != 2) || (sc != 1 && sc != 2)) return -1;
    uint32_t stride = (ac + sc) * 4;
    if (!node->reg_length || node->reg_length % stride) return -1;
    for (uint32_t offset = 0; offset < node->reg_length; offset += stride) {
        const uint8_t* data = node->reg_data + offset;
        uint64_t base = ac == 2 ? be64(data) : be32(data);
        uint64_t size = sc == 2 ? be64(data + ac * 4) : be32(data + ac * 4);
        if (!size || size > UINT64_MAX - base) return -1;
        if (reserved) {
            if (map->reserved_count == BOOT_RAM_RESERVATIONS) return -1;
            map->reserved[map->reserved_count++] = (BootRamRange){base, size};
        } else {
            if (map->bank_count == BOOT_RAM_BANKS) return -1;
            map->banks[map->bank_count++] = (BootRamRange){base, size};
        }
    }
    return 0;
}

static int parse(uintptr_t dtb_base, size_t available, DtbInfo* info, BootMemoryMap* map) {
    if (dtb_base == 0 || !info || available < FDT_HEADER_SIZE
        || dtb_base > UINTPTR_MAX - FDT_HEADER_SIZE) return -1;

    const uint8_t* blob = (const uint8_t*)dtb_base;
    const FdtHeader* header = (const FdtHeader*)blob;
    if (be32(&header->magic) != 0xD00DFEEDU) return -1;

    uint32_t total = be32(&header->totalsize);
    uint32_t struct_offset = be32(&header->off_dt_struct);
    uint32_t strings_offset = be32(&header->off_dt_strings);
    uint32_t reserve_offset = be32(&header->off_mem_rsvmap);
    uint32_t version = be32(&header->version);
    uint32_t last_compatible = be32(&header->last_comp_version);
    uint32_t struct_size = be32(&header->size_dt_struct);
    uint32_t strings_size = be32(&header->size_dt_strings);

    if (total < FDT_HEADER_SIZE || total > FDT_MAX_SIZE || total > available
        || dtb_base > UINTPTR_MAX - total
        || version < FDT_VERSION || last_compatible > FDT_VERSION
        || last_compatible > version
        || struct_offset < FDT_HEADER_SIZE
        || strings_offset < FDT_HEADER_SIZE
        || reserve_offset < FDT_HEADER_SIZE
        || (struct_offset & 3U) != 0
        || !range_valid(struct_offset, struct_size, total)
        || !range_valid(strings_offset, strings_size, total)
        || ranges_overlap(struct_offset, struct_size, strings_offset, strings_size)) {
        return -1;
    }

    uint32_t reserve_size;
    if (validate_reservation_map(blob, reserve_offset, total, &reserve_size) < 0
        || ranges_overlap(reserve_offset, reserve_size, struct_offset, struct_size)
        || ranges_overlap(reserve_offset, reserve_size, strings_offset, strings_size)) {
        return -1;
    }

    for (size_t i = 0; i < sizeof(*info); i++) ((uint8_t*)info)[i] = 0;
    if (map) {
        *map = (BootMemoryMap){0};
        for (uint32_t i = reserve_offset; i + 16 < reserve_offset + reserve_size; i += 16) {
            uint64_t base = be64(blob + i), size = be64(blob + i + 8);
            if (!size || size > UINT64_MAX - base || map->reserved_count == BOOT_RAM_RESERVATIONS) return -1;
            map->reserved[map->reserved_count++] = (BootRamRange){base, size};
        }
    }
    info->dtb_size = total;
    info->boot_cpuid_phys = be32(&header->boot_cpuid_phys);

    const uint8_t* structure = blob + struct_offset;
    const uint8_t* strings = blob + strings_offset;
    NodeState stack[FDT_MAX_DEPTH] = {0};
    uint32_t depth = 0;
    uint32_t position = 0;
    uint32_t cpu_address_cells = 0;
    uint32_t root_address_cells = 2;
    uint32_t root_size_cells = 1;
    uint32_t gic_interrupt_cells = 0;
    uint32_t gic_phandle = 0;
    uint32_t timer_parent = 0;
    const uint8_t* timer_interrupts = NULL;
    uint32_t timer_interrupts_length = 0;
    int saw_root = 0;
    int saw_end = 0;

    while (position < struct_size) {
        if (!range_valid(position, 4, struct_size)) return -1;
        uint32_t token = be32(structure + position);
        position += 4;

        if (token == FDT_BEGIN_NODE) {
            if (depth >= FDT_MAX_DEPTH) return -1;
            size_t name_length;
            if (bounded_string_length(structure + position,
                                      struct_size - position, &name_length) < 0) {
                return -1;
            }
            uint64_t occupied = (uint64_t)name_length + 1;
            uint64_t aligned = (occupied + 3) & ~3ULL;
            if (aligned > struct_size - position) return -1;

            NodeState* node = &stack[depth];
            for (size_t i = 0; i < sizeof(*node); i++) ((uint8_t*)node)[i] = 0;
            node->name = (const char*)structure + position;
            node->name_length = name_length;
            node->cpu_enabled = 1;
            node->address_cells = 2;
            node->size_cells = 1;
            node->is_reserved = depth == 1 && node_name_matches(node, "reserved-memory");
            if (depth > 0) node->resource_disabled = stack[depth - 1].resource_disabled;
            if (depth > 0) node->interrupt_parent = stack[depth - 1].interrupt_parent;
            node->is_psci = depth == 1 && node_name_matches(node, "psci");
            node->is_cpus = depth == 1 && string_equals(node->name, name_length, "cpus");
            node->is_cpu = depth == 2 && stack[depth - 1].is_cpus
                && node_name_matches(node, "cpu");
            if (depth == 0) {
                if (name_length != 0 || saw_root) return -1;
                saw_root = 1;
            }
            depth++;
            position += (uint32_t)aligned;
            continue;
        }

        if (token == FDT_END_NODE) {
            if (depth == 0) return -1;
            NodeState* node = &stack[depth - 1];
            if (node->is_cpu && add_cpu(info, node) < 0) return -1;
            if (map && !node->resource_disabled) {
                if (node->memory_type && depth != 2) return -1;
                if (depth == 2 && (node_name_matches(node, "memory") || node->memory_type)) {
                    if (!node->memory_type || memory_reg(map, node, root_address_cells, root_size_cells, 0) < 0)
                        return -1;
                }
                if (depth == 3 && stack[depth - 2].is_reserved) {
                    NodeState* parent = &stack[depth - 2];
                    if (!parent->empty_ranges || parent->address_cells != root_address_cells
                        || parent->size_cells != root_size_cells
                        || memory_reg(map, node, parent->address_cells, parent->size_cells, 1) < 0) return -1;
                }
                if (depth > 3 && stack[1].is_reserved) return -1;
            }
            // Deliberately support only untranslated root-bus resources here.
            if (depth == 2 && node->is_gic_v3 && !node->resource_disabled
                && root_address_cells == 2 && root_size_cells == 2) {
                if (node->reg_length < 32 || info->gicd_size
                    || (node->interrupt_cells != 3 && node->interrupt_cells != 4)) return -1;
                info->gicd_base = (uintptr_t)be64(node->reg_data);
                info->gicd_size = (size_t)be64(node->reg_data + 8);
                info->gicr_base = (uintptr_t)be64(node->reg_data + 16);
                info->gicr_size = (size_t)be64(node->reg_data + 24);
                gic_interrupt_cells = node->interrupt_cells;
                gic_phandle = node->phandle;
            }
            if (depth == 2 && node->is_arch_timer && !node->resource_disabled) {
                if (timer_interrupts) return -1;
                timer_interrupts = node->interrupts;
                timer_interrupts_length = node->interrupts_length;
                timer_parent = node->interrupt_parent;
            }
            if (depth == 2 && node->is_smmu_v3 && !node->resource_disabled
                && !info->has_smmu && root_address_cells == 2 && root_size_cells == 2
                && node->reg_length >= 16) {
                uintptr_t base = (uintptr_t)be64(node->reg_data);
                size_t size = (size_t)be64(node->reg_data + 8);
                if (base != 0 && size >= 0x20000U) {
                    info->smmu_base = base;
                    info->smmu_size = size;
                    info->has_smmu = 1;
                }
            }
            depth--;
            continue;
        }

        if (token == FDT_PROP) {
            if (depth == 0 || !range_valid(position, 8, struct_size)) return -1;
            uint32_t property_length = be32(structure + position);
            uint32_t name_offset = be32(structure + position + 4);
            position += 8;
            uint64_t aligned = ((uint64_t)property_length + 3) & ~3ULL;
            if (aligned > struct_size - position || name_offset >= strings_size) return -1;

            size_t property_name_length;
            if (bounded_string_length(strings + name_offset,
                                      strings_size - name_offset,
                                      &property_name_length) < 0) {
                return -1;
            }

            const char* property_name = (const char*)strings + name_offset;
            const uint8_t* data = structure + position;
            NodeState* node = &stack[depth - 1];

            if (string_equals(property_name, property_name_length, "#address-cells")) {
                if (property_length != 4) return -1;
                node->address_cells = be32(data);
            } else if (string_equals(property_name, property_name_length, "#size-cells")) {
                if (property_length != 4) return -1;
                node->size_cells = be32(data);
            } else if (string_equals(property_name, property_name_length, "ranges")) {
                node->empty_ranges = property_length == 0;
            } else if (string_equals(property_name, property_name_length, "device_type")) {
                node->memory_type = property_string_equals(data, property_length, "memory");
            }
            if (depth == 1 && property_length == 4) {
                if (string_equals(property_name, property_name_length, "#address-cells")) {
                    root_address_cells = be32(data);
                } else if (string_equals(property_name, property_name_length, "#size-cells")) {
                    root_size_cells = be32(data);
                }
            }
            if (string_equals(property_name, property_name_length, "compatible")) {
                node->is_gic_v3 = string_list_contains(data, property_length, "arm,gic-v3");
                node->is_arch_timer = string_list_contains(data, property_length, "arm,armv8-timer");
                node->is_smmu_v3 = string_list_contains(data, property_length, "arm,smmu-v3");
            } else if (string_equals(property_name, property_name_length, "reg")) {
                node->reg_data = data;
                node->reg_length = property_length;
            } else if (string_equals(property_name, property_name_length, "interrupts")) {
                node->interrupts = data;
                node->interrupts_length = property_length;
            } else if (string_equals(property_name, property_name_length, "#interrupt-cells")
                       && property_length == 4) {
                node->interrupt_cells = be32(data);
            } else if (string_equals(property_name, property_name_length, "phandle")
                       && property_length == 4) {
                node->phandle = be32(data);
            } else if (string_equals(property_name, property_name_length, "interrupt-parent")
                       && property_length == 4) {
                node->interrupt_parent = be32(data);
            } else if (string_equals(property_name, property_name_length, "status")) {
                node->resource_disabled = (depth > 1 && stack[depth - 2].resource_disabled)
                    || (!property_string_equals(data, property_length, "okay")
                        && !property_string_equals(data, property_length, "ok"));
            }

            // These are diagnostic labels, never authority for MMIO or allocation.
            char* label = NULL;
            size_t label_capacity = 0;
            if (depth == 1 && string_equals(property_name, property_name_length, "model")) {
                label = info->model;
                label_capacity = sizeof(info->model);
            } else if (depth == 1
                       && string_equals(property_name, property_name_length, "compatible")) {
                label = info->primary_compatible;
                label_capacity = sizeof(info->primary_compatible);
            } else if (depth == 2 && node_name_matches(node, "chosen")
                       && string_equals(property_name, property_name_length, "stdout-path")) {
                label = info->stdout_path;
                label_capacity = sizeof(info->stdout_path);
            } else if (depth == 2 && node_name_matches(node, "chosen")
                       && string_equals(property_name, property_name_length, "bootargs")) {
                label = info->bootargs;
                label_capacity = sizeof(info->bootargs);
            }
            if (label && copy_property_string(label, label_capacity, data, property_length) < 0) {
                return -1;
            }

            if (node->is_psci && string_equals(property_name, property_name_length, "method")) {
                if (property_string_equals(data, property_length, "hvc")) {
                    info->psci_conduit = PSCI_CONDUIT_HVC;
                } else if (property_string_equals(data, property_length, "smc")) {
                    info->psci_conduit = PSCI_CONDUIT_SMC;
                } else {
                    return -1;
                }
            } else if (node->is_cpus
                       && string_equals(property_name, property_name_length,
                                        "#address-cells")) {
                if (property_length != 4) return -1;
                cpu_address_cells = be32(data);
                if (cpu_address_cells != 1 && cpu_address_cells != 2) return -1;
            } else if (node->is_cpu) {
                if (string_equals(property_name, property_name_length, "device_type")) {
                    if (!property_string_equals(data, property_length, "cpu")) return -1;
                    node->cpu_has_device_type = 1;
                } else if (string_equals(property_name, property_name_length, "status")) {
                    if (property_string_equals(data, property_length, "disabled")) {
                        node->cpu_enabled = 0;
                    } else if (!property_string_equals(data, property_length, "okay")
                               && !property_string_equals(data, property_length, "ok")) {
                        return -1;
                    }
                } else if (string_equals(property_name, property_name_length, "reg")) {
                    if (cpu_address_cells == 0
                        || property_length != cpu_address_cells * sizeof(uint32_t)) {
                        return -1;
                    }
                    node->cpu_mpidr = cpu_address_cells == 1 ? be32(data) : be64(data);
                    node->cpu_has_reg = 1;
                } else if (string_equals(property_name, property_name_length,
                                         "enable-method")) {
                    node->cpu_enable_method = property_string_equals(
                        data, property_length, "psci")
                        ? DTB_CPU_ENABLE_PSCI : DTB_CPU_ENABLE_UNSUPPORTED;
                }
            } else if ((node_name_matches(node, "pl011")
                        || node_name_matches(node, "uart"))
                       && string_equals(property_name, property_name_length, "reg")) {
                if (property_length >= 16) info->uart_base = (uintptr_t)be64(data);
            } else if ((node_name_matches(node, "pl031")
                        || node_name_matches(node, "rtc"))
                       && string_equals(property_name, property_name_length, "reg")) {
                if (property_length >= 16) info->rtc_base = (uintptr_t)be64(data);
            } else if (node_name_matches(node, "intc")
                       && string_equals(property_name, property_name_length, "reg")) {
                if (property_length >= 32) {
                    info->gicd_base = (uintptr_t)be64(data);
                    info->gicr_base = (uintptr_t)be64(data + 16);
                }
            } else if (node_name_matches(node, "virtio_mmio")) {
                if (string_equals(property_name, property_name_length, "reg")) {
                    if (property_length >= 16 && info->virtio_mmio_base == 0) {
                        info->virtio_mmio_base = (uintptr_t)be64(data);
                    }
                    info->virtio_mmio_count++;
                } else if (string_equals(property_name, property_name_length,
                                         "interrupts")) {
                    // GIC interrupt specifiers are <type, number, flags>.
                    // The first cell is zero for an SPI; the SPI-relative
                    // number is the second cell and architectural INTIDs add 32.
                    if (property_length >= 12 && be32(data) == 0
                        && info->virtio_spi_base == 0) {
                        info->virtio_spi_base = be32(data + 4) + 32;
                    }
                }
            } else if (node_name_matches(node, "pcie")) {
                if (string_equals(property_name, property_name_length, "reg")) {
                    if (property_length >= 16) {
                        info->pcie_ecam_base = be64(data);
                        info->pcie_ecam_size = (size_t)be64(data + 8);
                    }
                } else if (string_equals(property_name, property_name_length, "ranges")) {
                    for (uint32_t off = 0; off + 28U <= property_length; off += 28U) {
                        const uint8_t* p = data + off;
                        uint32_t space = (be32(p) >> 24) & 3U;
                        uint64_t parent = be64(p + 12);
                        uint64_t sz = be64(p + 20);
                        if (space == 2U && info->pcie_mmio32_size == 0) {
                            info->pcie_mmio32_base = parent;
                            info->pcie_mmio32_size = sz;
                        } else if (space == 3U && info->pcie_mmio64_size == 0) {
                            info->pcie_mmio64_base = parent;
                            info->pcie_mmio64_size = sz;
                        }
                    }
                } else if (string_equals(property_name, property_name_length,
                                         "interrupt-map")) {
                    for (uint32_t off = 0; off + 40U <= property_length; off += 40U) {
                        const uint8_t* p = data + off;
                        uint32_t child_hi = be32(p);
                        uint32_t pin = be32(p + 12);
                        uint32_t irq_type = be32(p + 28);
                        uint32_t irq_num = be32(p + 32);
                        if (child_hi == 0U && pin >= 1U && pin <= 4U && irq_type == 0U) {
                            info->pcie_intx_spi[pin - 1U] = irq_num + 32U;
                        }
                    }
                }
            } else if (node_name_matches(node, "memory")
                       && string_equals(property_name, property_name_length, "reg")) {
                if (property_length >= 16) {
                    info->ram_base = (uintptr_t)be64(data);
                    info->ram_size = (size_t)be64(data + 8);
                }
            }

            position += (uint32_t)aligned;
            continue;
        }

        if (token == FDT_NOP) continue;
        if (token == FDT_END) {
            if (depth != 0 || !saw_root) return -1;
            saw_end = 1;
            break;
        }
        return -1;
    }

    if (!saw_end || info->cpu_count == 0) return -1;
    if (timer_interrupts && gic_interrupt_cells) {
        uint32_t stride = gic_interrupt_cells * 4;
        if (!gic_phandle || timer_parent != gic_phandle
            || timer_interrupts_length < 2 * stride || timer_interrupts_length % stride) return -1;
        // ARM architected timer binding: secure physical, non-secure physical, virtual, ...
        const uint8_t* physical = timer_interrupts + stride;
        if (be32(physical) != 1 || be32(physical + 4) > 15
            || (be32(physical + 8) & 15U) != 4
            || (gic_interrupt_cells == 4 && be32(physical + 12) != 0)) return -1;
        info->timer_intid = be32(physical + 4) + 16;
    }
    for (uint32_t i = 0; i < info->cpu_count; i++) {
        if (info->cpu_enable_method[i] == DTB_CPU_ENABLE_PSCI
            && info->psci_conduit == PSCI_CONDUIT_NONE) {
            return -1;
        }
    }
    if (info->pcie_ecam_base != 0 && info->pcie_ecam_size >= 0x100000U) {
        info->has_pcie = 1U;
        for (uint32_t i = 0; i < 4U; i++) {
            if (info->pcie_intx_spi[i] == 0U) {
                info->pcie_intx_spi[i] = 35U + i;
            }
        }
    }

    return 0;
}

int dtb_parse(uintptr_t dtb_base, DtbInfo* info) {
    if (dtb_base == 0 || dtb_base > UINTPTR_MAX - FDT_HEADER_SIZE) return -1;
    const FdtHeader* header = (const FdtHeader*)dtb_base;
    uint32_t total = be32(&header->totalsize);
    return dtb_parse_sized(dtb_base, total, info);
}

int dtb_parse_sized(uintptr_t base, size_t available, DtbInfo* info) {
    return parse(base, available, info, NULL);
}

int dtb_parse_memory(uintptr_t base, size_t available, DtbInfo* info, BootMemoryMap* map) {
    if (!map) return -1;
    int result = parse(base, available, info, map);
    if (result < 0) *map = (BootMemoryMap){0};
    return result;
}
