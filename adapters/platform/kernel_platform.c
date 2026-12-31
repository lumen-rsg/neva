#include "kernel_platform.h"
#include "debug.h"
#include "device_info.h"
#include "dtb.h"
#include "kernel_address.h"
#include "physical_access.h"
#include "early_console.h"
#include "boot_pmm.h"
#include "pmm.h"
#include "arch/arm64/psci.h"

#define FDT_MAGIC_BE            0xEDFE0DD0U
#define FDT_FALLBACK_SCAN_BYTES 0x100000UL

static DtbInfo g_boot_dtb;
static BootMemoryMap g_boot_mem_map;
static int g_boot_mem_valid;
static uintptr_t g_boot_dtb_va;

extern IConsole* pl011_uart_init(void);
extern int pl011_uart_enable_rx_irq(void);
extern char __image_phys_base[], __end[], __cpu_stack_slots_start[];

static const KernelPlatform g_platform = {
#ifdef NEVA_BOARD_RK3588
    .uart = 0xfeb50000, .rtc = 0, .gicd = 0xfe600000, .gicr = 0xfe680000,
    .gicd_size = 0x10000, .gicr_size = 0x100000,
    .fallback_ram_base = 0, .fallback_ram_size = 0,
    .extra_mmio_base = 0, .extra_mmio_size = 0,
    .require_boot_memory_map = 1, .rk3588 = 1, .dma_noncoherent = 1,
#else
    .uart = 0x09000000, .rtc = 0x09010000, .gicd = 0x08000000, .gicr = 0x080a0000,
    .gicd_size = 0x10000, .gicr_size = 0x100000,
    .fallback_ram_base = 0x40000000UL, .fallback_ram_size = 128U * 1024 * 1024,
    .extra_mmio_base = 0x0a000000UL, .extra_mmio_size = 0x4000,
    .require_boot_memory_map = 0, .rk3588 = 0, .dma_noncoherent = 0,
#endif
};
const KernelPlatform* kernel_platform(void) { return &g_platform; }

extern IConsole* dw_apb_uart_init(void);
extern int dw_apb_uart_enable_rx_irq(void);

IConsole* kernel_console_init(void) {
#ifdef NEVA_BOARD_RK3588
    return dw_apb_uart_init();
#else
    return pl011_uart_init();
#endif
}
int kernel_console_enable_rx_irq(void) {
#ifdef NEVA_BOARD_RK3588
    return dw_apb_uart_enable_rx_irq();
#else
    return pl011_uart_enable_rx_irq();
#endif
}
void kernel_console_emergency_putc(char value) {
#ifdef NEVA_BOARD_RK3588
    if (value == '\n') (void)early_console_putc('\r');
    (void)early_console_putc(value);
#else
    uintptr_t uart = (uintptr_t)mmio_to_kernel(g_platform.uart);
    while (*(volatile uint32_t*)(uart + 0x18) & (1U << 5)) {}
    *(volatile uint32_t*)uart = (uint8_t)value;
#endif
}

static uintptr_t scan_fdt_fallback(uintptr_t boot_arg) {
    if (boot_arg != 0) {
        return (uintptr_t)physical_to_kernel(boot_arg);
    }
    uintptr_t scan = (uintptr_t)physical_to_kernel(kernel_image_to_physical(__end));
    scan = (scan + 3U) & ~3UL;
    for (uintptr_t addr = scan; addr < scan + FDT_FALLBACK_SCAN_BYTES; addr += 4) {
        if (*(volatile uint32_t*)addr == FDT_MAGIC_BE) {
            return addr;
        }
    }
    return 0;
}

static int bootargs_has_token(const char* bootargs, const char* token) {
    if (!bootargs || !token || !token[0]) return 0;
    size_t tok_len = 0;
    while (token[tok_len]) tok_len++;
    const char* p = bootargs;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        if (!*p) break;
        const char* start = p;
        while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') p++;
        size_t len = (size_t)(p - start);
        if (len == tok_len) {
            int match = 1;
            for (size_t i = 0; i < len; i++) {
                if (start[i] != token[i]) {
                    match = 0;
                    break;
                }
            }
            if (match) return 1;
        }
    }
    return 0;
}

static uint32_t read_be32(uintptr_t addr) {
    const uint8_t* b = (const uint8_t*)addr;
    return ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16)
        | ((uint32_t)b[2] << 8) | (uint32_t)b[3];
}

int platform_boot_discover(uintptr_t boot_arg, DeviceInfo* out_info) {
    if (!out_info) return -1;
    *out_info = (DeviceInfo){ 0 };
    g_boot_mem_valid = 0;
    g_boot_dtb_va = scan_fdt_fallback(boot_arg);
    if (g_boot_dtb_va == 0) return -1;

    uint32_t dtb_total = read_be32(g_boot_dtb_va + 4U);
    if (dtb_parse_memory(g_boot_dtb_va, dtb_total, &g_boot_dtb, &g_boot_mem_map) == 0) {
        g_boot_mem_valid = 1;
    } else if (dtb_parse(g_boot_dtb_va, &g_boot_dtb) < 0) {
        g_boot_dtb_va = 0;
        return -1;
    }

    out_info->valid = 1;
    out_info->ram_base = g_boot_dtb.ram_base;
    out_info->ram_size = g_boot_dtb.ram_size;
    uint32_t count = g_boot_dtb.cpu_count;
    if (count > DEVICE_INFO_MAX_CPUS) count = DEVICE_INFO_MAX_CPUS;
    out_info->cpu_count = count;
    for (uint32_t i = 0; i < count; i++) {
        out_info->cpu_ids[i] = g_boot_dtb.cpu_mpidr[i];
        out_info->cpu_startable[i] =
            (g_boot_dtb.cpu_enable_method[i] == DTB_CPU_ENABLE_PSCI) ? 1U : 0U;
    }
    out_info->reset_method = g_boot_dtb.psci_conduit;
    out_info->console_uart_quiet = bootargs_has_token(g_boot_dtb.bootargs, "console=screen");
    out_info->platform_handle = &g_boot_dtb;
    return 0;
}

void platform_log_boot_info(const DeviceInfo* info) {
    (void)info;
    LOG_INFO_U("DTB: RAM size=", g_boot_dtb.ram_size);
    LOG_INFO_U("DTB: virtio count=", g_boot_dtb.virtio_mmio_count);
    LOG_INFO_U("DTB: cpu_count=", g_boot_dtb.cpu_count);
    LOG_INFO_U("DTB: psci_conduit=", g_boot_dtb.psci_conduit);
}

int platform_cpu_start(const DeviceInfo* info, uint64_t hw_cpu_id,
                       uintptr_t entry_physical, uint32_t logical_cpu_id) {
    PsciConduit conduit = (PsciConduit)(info ? info->reset_method : 0U);
    int64_t result = psci_cpu_on(conduit, hw_cpu_id, entry_physical, logical_cpu_id);
    if (result == PSCI_SUCCESS || result == PSCI_ON_PENDING
        || result == PSCI_ALREADY_ON) {
        return 0;
    }
    return -1;
}

int64_t platform_system_reset(uint32_t reset_method) {
    return psci_system_reset((PsciConduit)reset_method);
}

int64_t platform_system_off(uint32_t reset_method) {
    return psci_system_off((PsciConduit)reset_method);
}

int kernel_boot_memory(const DeviceInfo* info, BootMemoryMap* map) {
    if (!info || !info->valid || g_boot_dtb_va == 0 || !map) return -1;
    if (g_boot_dtb.gicd_base != g_platform.gicd
        || g_boot_dtb.gicr_base != g_platform.gicr
        || g_boot_dtb.gicd_size != g_platform.gicd_size
        || g_boot_dtb.gicr_size < g_platform.gicr_size
        || g_boot_dtb.timer_intid != 30) {
        return -1;
    }
    if (g_boot_mem_valid) {
        *map = g_boot_mem_map;
    } else if (dtb_parse_memory(g_boot_dtb_va, g_boot_dtb.dtb_size,
                                &g_boot_dtb, map) < 0) {
        return -1;
    }
    if (!pmm_metadata_size(map)) return -1;
    uintptr_t image = kernel_image_to_physical((void*)KERNEL_IMAGE_BASE);
    uintptr_t end = kernel_image_to_physical(__end);
    for (size_t i = 0; i < map->bank_count; i++) {
        if (map->banks[i].base + map->banks[i].size > (32UL << 30)) return -1;
    }
    if (boot_memory_reserve(map, image, end - image) < 0
        || boot_memory_reserve(map, kernel_to_physical((void*)g_boot_dtb_va),
                               g_boot_dtb.dtb_size) < 0) return -1;
    size_t bytes = pmm_metadata_size(map);
    if (!bytes) return -1;
    for (size_t bank = 0; bank < map->bank_count; bank++) {
        uintptr_t candidate = (map->banks[bank].base + 4095) & ~4095UL;
        uintptr_t limit = map->banks[bank].base + map->banks[bank].size;
        while (candidate < limit && bytes <= limit - candidate) {
            uintptr_t next = candidate;
            for (size_t i = 0; i < map->reserved_count; i++) {
                BootRamRange r = map->reserved[i];
                if (candidate < r.base + r.size && candidate + bytes > r.base) {
                    uintptr_t after = (r.base + r.size + 4095) & ~4095UL;
                    if (after > next) next = after;
                }
            }
            if (next == candidate)
                return pmm_init_mapped(map, candidate, physical_to_kernel(candidate), bytes);
            candidate = next;
        }
    }
    return -1;
}

void kernel_boot_publish(void) {
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    size_t line = 4UL << ((ctr >> 16) & 15U);
    for (uintptr_t p = KERNEL_IMAGE_BASE; p < (uintptr_t)__end; p += line) {
        if (p >= (uintptr_t)__cpu_stack_slots_start
            && (p - (uintptr_t)__cpu_stack_slots_start) % CPU_BOOT_STACK_STRIDE < 4096) continue;
        __asm__ volatile("dc cvac, %0" : : "r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

#ifdef NEVA_BOARD_RK3588
#include "platform_device.h"
#include "device_abi.h"

static volatile uint32_t* sd_register(uint32_t offset) {
    return (volatile uint32_t*)mmio_to_kernel(0xfe2c0000UL + offset);
}

static int sd_quiesce(void) {
    *sd_register(0x24) = 0; // Mask the peripheral before retiring its owner.
    *sd_register(0x00) = 7; // Controller, FIFO and DMA reset; DMA stays disabled.
    __asm__ volatile("dsb sy" ::: "memory");
    for (unsigned i = 0; i < 1000000U; i++) {
        if ((*sd_register(0x00) & 7U) == 0) {
            *sd_register(0x80) = 0;
            __asm__ volatile("dsb sy" ::: "memory");
            return 0;
        }
    }
    return -1;
}

static int sd_access(uint32_t offset, int write, uint32_t* value) {
    // A PIO capability cannot enable either DMA engine or provide descriptors.
    if (offset > 0x74 && offset != 0x200) return -1;
    if (write && offset == 0 && (*value & ((1U << 25) | (1U << 5)))) return -1;
    if (write) *sd_register(offset) = *value;
    else *value = *sd_register(offset);
    if (offset != 0x200U) {
        __asm__ volatile("dsb sy" ::: "memory");
    }
    return 0;
}

const PlatformDevice* kernel_platform_device(void) {
#if NEVA_SILT_SD
    static const PlatformDevice sd = {
        .name = "rk3588-sdmmc", .mmio_base = 0xfe2c0000, .mmio_bytes = 0x204,
        .device_id = 0x524b534400000001ULL, .vendor_id = 0x2207,
        .hardware_id = NEVA_HW_ID_RK3588_SDMMC,
        .device_class = NEVA_DEVICE_BLOCK, .intid = 235, .level_irq = 1,
        .quiesce = sd_quiesce, .access = sd_access,
    };
    return &sd;
#else
    (void)sd_quiesce;
    (void)sd_access;
    return NULL;
#endif
}
#else
#include "platform_device.h"
const PlatformDevice* kernel_platform_device(void) { return NULL; }
#endif
