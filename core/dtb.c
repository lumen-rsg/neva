//
// Minimal FDT (Flattened Device Tree) parser for Neva OS.
// Parses the QEMU virt DTB to discover hardware addresses.
//

#include "dtb.h"
#include "debug.h"

// FDT tokens
#define FDT_BEGIN_NODE  1
#define FDT_END_NODE    2
#define FDT_PROP        3
#define FDT_NOP         4
#define FDT_END         9

// FDT header offsets
#define FDT_MAGIC       0xEDFE0DD0  // big-endian 0xD00DFEED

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

static uint32_t be32(const void* p) {
    const uint8_t* b = (const uint8_t*)p;
    return ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) |
           ((uint32_t)b[2] << 8)  | (uint32_t)b[3];
}

static uint64_t be64(const void* p) {
    return ((uint64_t)be32(p) << 32) | be32((const uint8_t*)p + 4);
}

// Align to 4 bytes
static uint32_t align4(uint32_t v) {
    return (v + 3) & ~3U;
}

// Match node name prefix (e.g., "pl011" matches "pl011@9000000")
static int name_match(const char* node_name, const char* prefix) {
    while (*prefix) {
        if (*node_name != *prefix) return 0;
        node_name++;
        prefix++;
    }
    // Match if node_name is at '@' or '\0'
    return (*node_name == '@' || *node_name == '\0');
}

// Get property name from strings block
static const char* prop_name(const uint8_t* strings, uint32_t nameoff) {
    return (const char*)(strings + nameoff);
}

int dtb_parse(uintptr_t dtb_base, DtbInfo* info) {
    const FdtHeader* hdr = (const FdtHeader*)dtb_base;

    if (be32(&hdr->magic) != 0xD00DFEED) return -1;

    uint32_t struct_off = be32(&hdr->off_dt_struct);
    uint32_t strings_off = be32(&hdr->off_dt_strings);
    uint32_t struct_size = be32(&hdr->size_dt_struct);

    const uint8_t* structs = (const uint8_t*)(dtb_base + struct_off);
    const uint8_t* strings = (const uint8_t*)(dtb_base + strings_off);

    // Zero output
    for (size_t i = 0; i < sizeof(DtbInfo); i++) ((uint8_t*)info)[i] = 0;

    // Track current node name for property association
    char current_node[64] = {0};
    uint32_t pos = 0;

    while (pos < struct_size) {
        uint32_t token = be32(structs + pos);
        pos += 4;

        if (token == FDT_BEGIN_NODE) {
            // Read node name
            const char* name = (const char*)(structs + pos);
            int len = 0;
            while (name[len] && len < 63) len++;
            for (int i = 0; i <= len; i++) current_node[i] = name[i];
            pos += align4(len + 1);
        }
        else if (token == FDT_END_NODE) {
            current_node[0] = '\0';
        }
        else if (token == FDT_PROP) {
            uint32_t prop_len = be32(structs + pos);
            uint32_t nameoff = be32(structs + pos + 4);
            pos += 8;

            const uint8_t* prop_data = structs + pos;
            pos += align4(prop_len);

            const char* pname = prop_name(strings, nameoff);

            // Match properties based on current node name
            if (name_match(current_node, "psci")) {
                // Detect PSCI conduit: "hvc" → 1, "smc" → 2
                if (pname[0] == 'm' && pname[1] == 'e' &&
                    pname[2] == 't' && pname[3] == 'h' && pname[4] == 'o' && pname[5] == 'd') {
                    if (prop_len >= 3 && prop_data[0] == 'h' && prop_data[1] == 'v' && prop_data[2] == 'c') {
                        info->psci_conduit = 1;  // HVC
                    } else if (prop_len >= 3 && prop_data[0] == 's' && prop_data[1] == 'm' && prop_data[2] == 'c') {
                        info->psci_conduit = 2;  // SMC
                    }
                }
            }
            else if (name_match(current_node, "cpu")) {
                // Count CPU subnodes and read their MPIDR affinity from "reg"
                if (pname[0] == 'r' && pname[1] == 'e' && pname[2] == 'g' && pname[3] == '\0') {
                    if (prop_len >= 4 && info->cpu_count < DTB_MAX_CPUS) {
                        uint32_t mpidr = be32(prop_data);
                        info->cpu_mpidr[info->cpu_count] = mpidr;
                        info->cpu_count++;
                    }
                }
            }
            else if (name_match(current_node, "pl011") ||
                name_match(current_node, "uart")) {
                if (pname[0] == 'r' && pname[1] == 'e' && pname[2] == 'g' && pname[3] == '\0') {
                    if (prop_len >= 16) {
                        info->uart_base = (uintptr_t)be64(prop_data);
                    }
                }
            }
            else if (name_match(current_node, "intc")) {
                if (pname[0] == 'r' && pname[1] == 'e' && pname[2] == 'g' && pname[3] == '\0') {
                    if (prop_len >= 32) {
                        info->gicd_base = (uintptr_t)be64(prop_data);
                        info->gicr_base = (uintptr_t)be64(prop_data + 16);
                    }
                }
            }
            else if (name_match(current_node, "virtio_mmio")) {
                if (pname[0] == 'r' && pname[1] == 'e' && pname[2] == 'g' && pname[3] == '\0') {
                    if (prop_len >= 16 && info->virtio_mmio_base == 0) {
                        info->virtio_mmio_base = (uintptr_t)be64(prop_data);
                    }
                    info->virtio_mmio_count++;
                }
                if (pname[0] == 'i' && pname[1] == 'n' && pname[2] == 't') {
                    if (prop_len >= 4 && info->virtio_spi_base == 0) {
                        info->virtio_spi_base = be32(prop_data) + 32;
                    }
                }
            }
            else if (name_match(current_node, "memory")) {
                if (pname[0] == 'r' && pname[1] == 'e' && pname[2] == 'g' && pname[3] == '\0') {
                    if (prop_len >= 16) {
                        info->ram_base = (uintptr_t)be64(prop_data);
                        info->ram_size = (size_t)be64(prop_data + 8);
                    }
                }
            }
        }
        else if (token == FDT_NOP) {
            // Skip
        }
        else if (token == FDT_END) {
            break;
        }
    }

    LOG_INFO_U("DTB: UART=", info->uart_base);
    LOG_INFO_U("DTB: GICD=", info->gicd_base);
    LOG_INFO_U("DTB: RAM base=", info->ram_base);
    LOG_INFO_U("DTB: RAM size=", info->ram_size);
    LOG_INFO_U("DTB: virtio count=", info->virtio_mmio_count);
    LOG_INFO_U("DTB: cpu_count=", info->cpu_count);
    LOG_INFO_U("DTB: psci_conduit=", info->psci_conduit);

    return 0;
}
