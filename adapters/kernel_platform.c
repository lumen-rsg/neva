#include "kernel_platform.h"
#include "kernel_address.h"
#include "physical_access.h"
#include "early_console.h"
#include "boot_pmm.h"
#include "pmm.h"

extern IConsole* pl011_uart_init(void);
extern int pl011_uart_enable_rx_irq(void);
extern char __image_phys_base[], __end[], __cpu_stack_slots_start[];

static const KernelPlatform g_platform = {
#ifdef NEVA_BOARD_RK3588
    .uart = 0xfeb50000, .gicd = 0xfe600000, .gicr = 0xfe680000,
    .gicd_size = 0x10000, .gicr_size = 0x100000,
    .fallback_ram_base = 0, .fallback_ram_size = 0,
    .extra_mmio_base = 0, .extra_mmio_size = 0,
    .require_boot_memory_map = 1, .rk3588 = 1,
#else
    .uart = 0x09000000, .gicd = 0x08000000, .gicr = 0x080a0000,
    .gicd_size = 0x10000, .gicr_size = 0x100000,
    .fallback_ram_base = 0x40000000UL, .fallback_ram_size = 128U * 1024 * 1024,
    .extra_mmio_base = 0x0a000000UL, .extra_mmio_size = 0x4000,
    .require_boot_memory_map = 0, .rk3588 = 0,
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

int kernel_boot_memory(uintptr_t dtb, DtbInfo* info, BootMemoryMap* map) {
    if (!dtb || !info || dtb_parse_memory(dtb, info->dtb_size, info, map) < 0
        || !pmm_metadata_size(map)) return -1;
    uintptr_t image = kernel_image_to_physical((void*)KERNEL_IMAGE_BASE);
    uintptr_t end = kernel_image_to_physical(__end);
    for (size_t i = 0; i < map->bank_count; i++) {
        if (map->banks[i].base + map->banks[i].size > (32UL << 30)) return -1;
    }
    if (boot_memory_reserve(map, image, end - image) < 0
        || boot_memory_reserve(map, kernel_to_physical((void*)dtb), info->dtb_size) < 0) return -1;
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
    __asm__ volatile("dsb sy" ::: "memory");
    return 0;
}

const PlatformDevice* kernel_platform_device(void) {
#if NEVA_SILT_SD
    static const PlatformDevice sd = {
        .name = "rk3588-sdmmc", .mmio_base = 0xfe2c0000, .mmio_bytes = 0x204,
        .device_id = 0x524b534400000001ULL, .vendor_id = 0x2207,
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
