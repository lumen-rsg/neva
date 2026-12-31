#include "platform_device.h"
#include "arch_cpu.h"
#include "debug.h"
#include "device_abi.h"
#include "device_resource.h"
#include "dtb.h"
#include "kernel_address.h"
#include "mmu.h"

#include <stddef.h>
#include <stdint.h>

#define PCI_VENDOR_VIRTIO           0x1AF4U
#define PCI_DEVICE_VIRTIO_NET_TRANS 0x1000U
#define PCI_DEVICE_VIRTIO_BLK_TRANS 0x1001U
#define PCI_DEVICE_VIRTIO_NET       0x1041U
#define PCI_DEVICE_VIRTIO_BLK       0x1042U
#define PCI_DEVICE_VIRTIO_GPU       0x1050U
#define PCI_DEVICE_VIRTIO_INPUT     0x1052U
#define PCI_DEVICE_VIRTIO_SND       0x1059U

#ifndef NEVA_HW_ID_VIRTIO_NET_PCI
#define NEVA_HW_ID_VIRTIO_NET_PCI   NEVA_HARDWARE_ID(NEVA_BUS_PCI, 0x1041U)
#endif
#ifndef NEVA_HW_ID_VIRTIO_BLK_PCI
#define NEVA_HW_ID_VIRTIO_BLK_PCI   NEVA_HARDWARE_ID(NEVA_BUS_PCI, 0x1042U)
#endif
#ifndef NEVA_HW_ID_VIRTIO_INPUT_PCI
#define NEVA_HW_ID_VIRTIO_INPUT_PCI NEVA_HARDWARE_ID(NEVA_BUS_PCI, 0x1052U)
#endif

#define PCI_CFG_VENDOR_ID        0x00U
#define PCI_CFG_DEVICE_ID        0x02U
#define PCI_CFG_COMMAND          0x04U
#define PCI_CFG_STATUS           0x06U
#define PCI_CFG_HEADER_TYPE      0x0EU
#define PCI_CFG_BAR0             0x10U
#define PCI_CFG_CAP_PTR          0x34U
#define PCI_CFG_INTERRUPT_PIN    0x3DU

#define PCI_CMD_IO_SPACE         (1U << 0)
#define PCI_CMD_MEM_SPACE        (1U << 1)
#define PCI_CMD_BUS_MASTER       (1U << 2)
#define PCI_CMD_INTX_DISABLE     (1U << 10)
#define PCI_STATUS_CAP_LIST      (1U << 4)

#define PCI_CAP_ID_VNDR          0x09U
#define VIRTIO_PCI_CAP_COMMON    1U
#define VIRTIO_PCI_CAP_SHM       8U
#define VIRTIO_GPU_SHM_HOST_VIS  1U
#define VIRTIO_PCI_COMMON_STATUS 0x14U
#define VIRTIO_PCI_COMMON_SIZE   56ULL

#define PCI_ECAM_BUS0_BYTES      0x00100000ULL
#define PCI_ECAM_FUNC_BYTES      4096ULL
#define PCI_MAX_SLOTS            32U
#define PCI_MAX_FUNCS            8U
#define PCI_MAX_CAPS             48U
#define PCI_MAX_DEVICES          16U

typedef struct {
    const char* name;
    uint32_t hardware_id;
    uint32_t device_class;
    uint32_t virtio_id;
    uint8_t probe_shm;
} PciVirtioMatch;

static int pci_match_virtio_device(uint16_t device, PciVirtioMatch* out) {
    switch (device) {
    case PCI_DEVICE_VIRTIO_NET:
    case PCI_DEVICE_VIRTIO_NET_TRANS:
        *out = (PciVirtioMatch){
            .name = "virtio-net-pci",
            .hardware_id = NEVA_HW_ID_VIRTIO_NET_PCI,
            .device_class = NEVA_DEVICE_NETWORK,
            .virtio_id = 1U,
            .probe_shm = 0U,
        };
        return 1;
    case PCI_DEVICE_VIRTIO_BLK:
    case PCI_DEVICE_VIRTIO_BLK_TRANS:
        *out = (PciVirtioMatch){
            .name = "virtio-blk-pci",
            .hardware_id = NEVA_HW_ID_VIRTIO_BLK_PCI,
            .device_class = NEVA_DEVICE_BLOCK,
            .virtio_id = 2U,
            .probe_shm = 0U,
        };
        return 1;
    case PCI_DEVICE_VIRTIO_GPU:
        *out = (PciVirtioMatch){
            .name = "virtio-gpu-pci",
            .hardware_id = NEVA_HW_ID_VIRTIO_GPU_PCI,
            .device_class = NEVA_DEVICE_DISPLAY,
            .virtio_id = 16U,
            .probe_shm = 1U,
        };
        return 1;
    case PCI_DEVICE_VIRTIO_INPUT:
        *out = (PciVirtioMatch){
            .name = "virtio-input-pci",
            .hardware_id = NEVA_HW_ID_VIRTIO_INPUT_PCI,
            .device_class = NEVA_DEVICE_INPUT,
            .virtio_id = 18U,
            .probe_shm = 0U,
        };
        return 1;
    case PCI_DEVICE_VIRTIO_SND:
        *out = (PciVirtioMatch){
            .name = "virtio-snd-pci",
            .hardware_id = NEVA_HW_ID_VIRTIO_SND_PCI,
            .device_class = NEVA_DEVICE_AUDIO,
            .virtio_id = 25U,
            .probe_shm = 0U,
        };
        return 1;
    default:
        return 0;
    }
}

static uint64_t g_pci_common_cfg_pa[PCI_MAX_DEVICES];
static uint32_t g_pci_device_count;

static uint64_t align_up_u64(uint64_t v, uint64_t align) {
    return (v + align - 1ULL) & ~(align - 1ULL);
}

static uint8_t ecam_read8(uint64_t base, uint32_t off) {
    return *(const volatile uint8_t*)mmio_to_kernel((uintptr_t)(base + off));
}

static uint16_t ecam_read16(uint64_t base, uint32_t off) {
    return *(const volatile uint16_t*)mmio_to_kernel((uintptr_t)(base + off));
}

static void ecam_write16(uint64_t base, uint32_t off, uint16_t val) {
    *(volatile uint16_t*)mmio_to_kernel((uintptr_t)(base + off)) = val;
    arch_memory_barrier_system();
}

static uint32_t ecam_read32(uint64_t base, uint32_t off) {
    return *(const volatile uint32_t*)mmio_to_kernel((uintptr_t)(base + off));
}

static void ecam_write32(uint64_t base, uint32_t off, uint32_t val) {
    *(volatile uint32_t*)mmio_to_kernel((uintptr_t)(base + off)) = val;
    arch_memory_barrier_system();
}

static int pci_virtio_quiesce(void* context) {
    const uint64_t* common_pa = (const uint64_t*)context;
    if (!common_pa || *common_pa == 0ULL) return -1;
    volatile uint8_t* status =
        (volatile uint8_t*)mmio_to_kernel((uintptr_t)(*common_pa + VIRTIO_PCI_COMMON_STATUS));
    *status = 0U;
    arch_memory_barrier_system();
    for (uint32_t spin = 0; spin < 1000000U; spin++) {
        if (*status == 0U) {
            arch_memory_barrier_system();
            return 0;
        }
    }
    return -1;
}

typedef struct {
    uint64_t mmio32_cur;
    uint64_t mmio32_end;
    uint64_t mmio64_cur;
    uint64_t mmio64_end;
} PciBarAllocator;

static int alloc_bar_range(PciBarAllocator* alloc, uint64_t size, int is_64bit,
                           uint64_t* out_addr) {
    if (size == 0ULL || (size & (size - 1ULL)) != 0ULL) return -1;
    uint64_t align = size > MMU_PAGE_SIZE ? size : MMU_PAGE_SIZE;
    if (is_64bit && alloc->mmio64_end > alloc->mmio64_cur) {
        if (alloc->mmio64_cur <= UINT64_MAX - (align - 1ULL)) {
            uint64_t addr = align_up_u64(alloc->mmio64_cur, align);
            if (addr >= alloc->mmio64_cur && addr <= alloc->mmio64_end
                && size <= alloc->mmio64_end - addr) {
                alloc->mmio64_cur = addr + size;
                *out_addr = addr;
                return 0;
            }
        }
    }
    if (alloc->mmio32_end > alloc->mmio32_cur
        && alloc->mmio32_cur <= UINT64_MAX - (align - 1ULL)) {
        uint64_t addr = align_up_u64(alloc->mmio32_cur, align);
        if (addr >= alloc->mmio32_cur && addr <= alloc->mmio32_end
            && size <= alloc->mmio32_end - addr) {
            alloc->mmio32_cur = addr + size;
            *out_addr = addr;
            return 0;
        }
    }
    return -1;
}

int platform_discover_pci_devices(const DtbInfo* hardware) {
    if (!hardware || !hardware->has_pcie || hardware->pcie_ecam_size < PCI_ECAM_BUS0_BYTES) {
        return 0;
    }
    if (mmu_map_kernel_mmio((uintptr_t)hardware->pcie_ecam_base,
                            (size_t)PCI_ECAM_BUS0_BYTES) < 0) {
        return -1;
    }

    uint64_t mmio32_end =
        hardware->pcie_mmio32_size <= UINT64_MAX - hardware->pcie_mmio32_base
            ? hardware->pcie_mmio32_base + hardware->pcie_mmio32_size
            : hardware->pcie_mmio32_base;
    uint64_t mmio64_end =
        hardware->pcie_mmio64_size <= UINT64_MAX - hardware->pcie_mmio64_base
            ? hardware->pcie_mmio64_base + hardware->pcie_mmio64_size
            : hardware->pcie_mmio64_base;
    PciBarAllocator alloc = {
        .mmio32_cur = hardware->pcie_mmio32_base,
        .mmio32_end = mmio32_end,
        .mmio64_cur = hardware->pcie_mmio64_base,
        .mmio64_end = mmio64_end,
    };

    for (uint32_t slot = 0; slot < PCI_MAX_SLOTS; slot++) {
        uint64_t fn0_pa = hardware->pcie_ecam_base + ((uint64_t)slot << 15);
        uint16_t fn0_vendor = ecam_read16(fn0_pa, PCI_CFG_VENDOR_ID);
        if (fn0_vendor == 0xFFFFU) continue;
        uint8_t header = ecam_read8(fn0_pa, PCI_CFG_HEADER_TYPE);
        uint32_t max_func = (header & 0x80U) != 0U ? PCI_MAX_FUNCS : 1U;

        for (uint32_t func = 0; func < max_func; func++) {
            uint64_t fn_pa = hardware->pcie_ecam_base
                + ((uint64_t)slot << 15) + ((uint64_t)func << 12);
            uint16_t vendor = ecam_read16(fn_pa, PCI_CFG_VENDOR_ID);
            if (vendor == 0xFFFFU) continue;
            uint16_t device = ecam_read16(fn_pa, PCI_CFG_DEVICE_ID);
            PciVirtioMatch match;
            if (vendor != PCI_VENDOR_VIRTIO
                || !pci_match_virtio_device(device, &match)) {
                continue;
            }
            if (g_pci_device_count >= PCI_MAX_DEVICES) break;

            uint16_t cmd = ecam_read16(fn_pa, PCI_CFG_COMMAND);
            ecam_write16(fn_pa, PCI_CFG_COMMAND,
                         (uint16_t)(cmd & ~(PCI_CMD_IO_SPACE | PCI_CMD_MEM_SPACE
                                            | PCI_CMD_BUS_MASTER)));

            uint64_t bar_phys[6] = { 0 };
            uint64_t bar_size[6] = { 0 };
            uint8_t bar_pref[6] = { 0 };

            for (uint32_t bar = 0; bar < 6U;) {
                uint32_t off = PCI_CFG_BAR0 + bar * 4U;
                uint32_t orig = ecam_read32(fn_pa, off);
                if ((orig & 1U) != 0U) {
                    bar++;
                    continue;
                }
                int is_64 = ((orig >> 1) & 3U) == 2U;
                int is_pref = (orig & 8U) != 0U;
                if (is_64 && bar >= 5U) break;

                ecam_write32(fn_pa, off, 0xFFFFFFFFU);
                uint32_t mask_lo = ecam_read32(fn_pa, off);
                if (is_64) {
                    uint32_t off_hi = off + 4U;
                    uint32_t orig_hi = ecam_read32(fn_pa, off_hi);
                    ecam_write32(fn_pa, off_hi, 0xFFFFFFFFU);
                    uint32_t mask_hi = ecam_read32(fn_pa, off_hi);
                    uint64_t mask = ((uint64_t)mask_hi << 32) | (uint64_t)(mask_lo & ~0xFULL);
                    if ((mask_lo & ~0xFULL) == 0U && mask_hi == 0U) {
                        ecam_write32(fn_pa, off, orig);
                        ecam_write32(fn_pa, off_hi, orig_hi);
                        bar += 2U;
                        continue;
                    }
                    uint64_t sz = (~mask) + 1ULL;
                    uint64_t assigned = 0ULL;
                    if (sz == 0ULL || (sz & (sz - 1ULL)) != 0ULL
                        || alloc_bar_range(&alloc, sz, 1, &assigned) < 0) {
                        ecam_write32(fn_pa, off, orig);
                        ecam_write32(fn_pa, off_hi, orig_hi);
                        bar += 2U;
                        continue;
                    }
                    ecam_write32(fn_pa, off, (uint32_t)assigned);
                    ecam_write32(fn_pa, off_hi, (uint32_t)(assigned >> 32));
                    bar_phys[bar] = assigned;
                    bar_size[bar] = sz;
                    bar_pref[bar] = is_pref ? 1U : 0U;
                    bar += 2U;
                } else {
                    uint32_t m32 = mask_lo & ~0xFU;
                    if (m32 == 0U) {
                        ecam_write32(fn_pa, off, orig);
                        bar++;
                        continue;
                    }
                    uint64_t sz = ((uint64_t)(~m32) + 1ULL) & 0xFFFFFFFFULL;
                    uint64_t assigned = 0ULL;
                    if (sz == 0ULL || (sz & (sz - 1ULL)) != 0ULL
                        || alloc_bar_range(&alloc, sz, 0, &assigned) < 0) {
                        ecam_write32(fn_pa, off, orig);
                        bar++;
                        continue;
                    }
                    ecam_write32(fn_pa, off, (uint32_t)assigned);
                    bar_phys[bar] = assigned;
                    bar_size[bar] = sz;
                    bar_pref[bar] = is_pref ? 1U : 0U;
                    bar++;
                }
            }

            ecam_write16(fn_pa, PCI_CFG_COMMAND,
                         (uint16_t)((cmd | PCI_CMD_MEM_SPACE | PCI_CMD_BUS_MASTER)
                                    & ~PCI_CMD_INTX_DISABLE));

            uint8_t modern_bar = 0xFFU;
            uint32_t common_off = 0U;
            uint8_t shm_bar = 0xFFU;
            int has_shm = 0;

            if ((ecam_read16(fn_pa, PCI_CFG_STATUS) & PCI_STATUS_CAP_LIST) != 0U) {
                uint8_t ptr = (uint8_t)(ecam_read8(fn_pa, PCI_CFG_CAP_PTR) & 0xFCU);
                for (uint32_t step = 0; step < PCI_MAX_CAPS && ptr >= 0x40U; step++) {
                    uint8_t cap_id = ecam_read8(fn_pa, ptr + 0U);
                    uint8_t next = (uint8_t)(ecam_read8(fn_pa, ptr + 1U) & 0xFCU);
                    uint8_t cap_len = ecam_read8(fn_pa, ptr + 2U);
                    if (cap_id == PCI_CAP_ID_VNDR && cap_len >= 16U) {
                        uint8_t cfg_type = ecam_read8(fn_pa, ptr + 3U);
                        uint8_t cap_bar = ecam_read8(fn_pa, ptr + 4U);
                        uint8_t shm_id = ecam_read8(fn_pa, ptr + 5U);
                        uint32_t cap_off = ecam_read32(fn_pa, ptr + 8U);
                        if (cfg_type == VIRTIO_PCI_CAP_COMMON && modern_bar == 0xFFU) {
                            modern_bar = cap_bar;
                            common_off = cap_off;
                        } else if (match.probe_shm
                                   && cfg_type == VIRTIO_PCI_CAP_SHM
                                   && shm_id == VIRTIO_GPU_SHM_HOST_VIS
                                   && !has_shm) {
                            shm_bar = cap_bar;
                            has_shm = 1;
                        }
                    }
                    if (next == ptr) break;
                    ptr = next;
                }
            }

            if (modern_bar >= 6U || bar_size[modern_bar] == 0ULL
                || (bar_phys[modern_bar] & (MMU_PAGE_SIZE - 1ULL)) != 0ULL
                || common_off > bar_size[modern_bar]
                || bar_size[modern_bar] - common_off < VIRTIO_PCI_COMMON_SIZE
                || bar_phys[modern_bar] > UINT64_MAX - common_off) {
                continue;
            }
            uint64_t common_pa = bar_phys[modern_bar] + common_off;
            if (mmu_map_kernel_mmio((uintptr_t)(common_pa & ~(uint64_t)(MMU_PAGE_SIZE - 1ULL)),
                                    MMU_PAGE_SIZE) < 0) {
                return -1;
            }

            uint32_t pci_slot_idx = g_pci_device_count++;
            g_pci_common_cfg_pa[pci_slot_idx] = common_pa;

            uint8_t pin = ecam_read8(fn_pa, PCI_CFG_INTERRUPT_PIN);
            uint32_t swizzle = (pin >= 1U && pin <= 4U)
                ? ((slot + (uint32_t)(pin - 1U)) & 3U) : (slot & 3U);
            uint32_t intid = hardware->pcie_intx_spi[swizzle];

            DeviceDescriptor desc = {
                .name = match.name,
                .instance_index = pci_slot_idx,
                .mmio_base = (uintptr_t)bar_phys[modern_bar],
                .mmio_bytes = (size_t)align_up_u64(bar_size[modern_bar], MMU_PAGE_SIZE),
                .device_id = 0x5650434900000000ULL
                    | ((uint64_t)slot << 8) | (uint64_t)func,
                .vendor_id = PCI_VENDOR_VIRTIO,
                .hardware_id = match.hardware_id,
                .device_class = match.device_class,
                .intid = intid,
                .dma_mode = NEVA_DMA_BOUNCE,
                .flags = NEVA_DEVICE_FLAG_RESETTABLE | NEVA_DEVICE_FLAG_DMA_CAPABLE,
                .has_irq = 1,
                .has_mmio = 1,
                .level_irq = 1,
                .is_usb = 0,
                .transport_context = &g_pci_common_cfg_pa[pci_slot_idx],
                .quiesce = pci_virtio_quiesce,
                .access = NULL,
            };
            desc.mmio_regions[0] = (DeviceMmioRegion){
                .physical_base = (uintptr_t)bar_phys[modern_bar],
                .byte_length = (size_t)align_up_u64(bar_size[modern_bar], MMU_PAGE_SIZE),
                .flags = NEVA_MMIO_FLAG_READ | NEVA_MMIO_FLAG_WRITE | NEVA_MMIO_FLAG_DIRECT,
            };
            desc.mmio_regions[1] = (DeviceMmioRegion){
                .physical_base = (uintptr_t)fn_pa,
                .byte_length = (size_t)PCI_ECAM_FUNC_BYTES,
                .flags = NEVA_MMIO_FLAG_READ | NEVA_MMIO_FLAG_DIRECT,
            };
            desc.mmio_count = 2U;
            if (has_shm && shm_bar < 6U && bar_size[shm_bar] >= MMU_PAGE_SIZE
                && (bar_phys[shm_bar] & (MMU_PAGE_SIZE - 1ULL)) == 0ULL) {
                uint32_t shm_flags = NEVA_MMIO_FLAG_READ | NEVA_MMIO_FLAG_WRITE
                    | NEVA_MMIO_FLAG_DIRECT;
                if (bar_pref[shm_bar] != 0U) {
                    shm_flags |= NEVA_MMIO_FLAG_PREFETCHABLE;
                }
                desc.mmio_regions[2] = (DeviceMmioRegion){
                    .physical_base = (uintptr_t)bar_phys[shm_bar],
                    .byte_length = (size_t)bar_size[shm_bar],
                    .flags = shm_flags,
                };
                desc.mmio_count = 3U;
            }

            LOG_INFO_U("device catalog: virtio-pci id=", match.virtio_id);
            LOG_INFO_U("device catalog: slot=", slot);
            if (desc.mmio_count >= 3U) {
                LOG_INFO_U("device catalog: hostmem_mb=",
                           desc.mmio_regions[2].byte_length >> 20U);
            }
            if (device_resource_register(&desc) < 0) break;
        }
    }
    return 0;
}
