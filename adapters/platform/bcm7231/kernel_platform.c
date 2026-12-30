#include "boot_pmm.h"
#include "debug.h"
#include "device_info.h"
#include "early_console.h"
#include "hw_rng.h"
#include "hw_rtc.h"
#include "iommu.h"
#include "kernel_address.h"
#include "kernel_platform.h"
#include "physical_access.h"
#include "platform_device.h"
#include "pmm.h"
#include <stddef.h>
#include <stdint.h>

#define BCM7231_BANK0_BASE 0x00000000UL
#define BCM7231_BANK0_SIZE (256UL * 1024UL * 1024UL)
#define BCM7231_UARTA_PA   0x10406980UL

#define SUN_TOP_CTRL_RESET_SOURCE 0xB0404304UL
#define SUN_TOP_CTRL_SW_RESET     0xB0404308UL

extern IConsole* brcm_16550_uart_init(void);
extern int brcm_16550_uart_enable_rx_irq(void);
extern char __end[];

static const KernelPlatform g_platform = {
    .uart = BCM7231_UARTA_PA,
    .rtc = 0,
    .gicd = 0,
    .gicr = 0,
    .gicd_size = 0,
    .gicr_size = 0,
    .fallback_ram_base = BCM7231_BANK0_BASE,
    .fallback_ram_size = BCM7231_BANK0_SIZE,
    .extra_mmio_base = 0,
    .extra_mmio_size = 0,
    .require_boot_memory_map = 1,
    .rk3588 = 0,
    .dma_noncoherent = 1,
};

const KernelPlatform* kernel_platform(void) {
    return &g_platform;
}

IConsole* kernel_console_init(void) {
    return brcm_16550_uart_init();
}

int kernel_console_enable_rx_irq(void) {
    return brcm_16550_uart_enable_rx_irq();
}

void kernel_console_emergency_putc(char value) {
    if (value == '\n') (void)early_console_putc('\r');
    (void)early_console_putc(value);
}

int platform_boot_discover(uintptr_t boot_arg, DeviceInfo* out_info) {
    (void)boot_arg;
    if (!out_info) return -1;
    *out_info = (DeviceInfo){ 0 };
    out_info->valid = 1;
    out_info->ram_base = BCM7231_BANK0_BASE;
    out_info->ram_size = BCM7231_BANK0_SIZE;
    out_info->cpu_count = 1;
    out_info->cpu_ids[0] = 0;
    out_info->cpu_startable[0] = 0;
    out_info->reset_method = 1;
    return 0;
}

void platform_log_boot_info(const DeviceInfo* info) {
    (void)info;
    LOG_INFO_U("BCM7231B2: Bank 0 RAM size=", BCM7231_BANK0_SIZE);
}

int platform_cpu_start(const DeviceInfo* info, uint64_t hw_cpu_id,
                       uintptr_t entry_physical, uint32_t logical_cpu_id) {
    (void)info;
    (void)hw_cpu_id;
    (void)entry_physical;
    (void)logical_cpu_id;
    return -1;
}

int64_t platform_system_reset(uint32_t reset_method) {
    (void)reset_method;
    *(volatile uint32_t*)SUN_TOP_CTRL_RESET_SOURCE = 1U;
    __asm__ volatile("sync" ::: "memory");
    *(volatile uint32_t*)SUN_TOP_CTRL_SW_RESET = 1U;
    __asm__ volatile("sync" ::: "memory");
    for (;;) {
        __asm__ volatile("sll $zero, $zero, 1" ::: "memory");
    }
}

int64_t platform_system_off(uint32_t reset_method) {
    return platform_system_reset(reset_method);
}

int kernel_boot_memory(const DeviceInfo* info, BootMemoryMap* map) {
    (void)info;
    if (!map) return -1;
    *map = (BootMemoryMap){ 0 };
    map->banks[0] = (BootRamRange){
        .base = BCM7231_BANK0_BASE,
        .size = BCM7231_BANK0_SIZE,
    };
    map->bank_count = 1;

    uintptr_t image = kernel_image_to_physical((void*)KERNEL_IMAGE_BASE);
    uintptr_t end = kernel_image_to_physical(__end);
    // Reserve exception vectors [0x0, 0x10000) and the kernel image.
    if (boot_memory_reserve(map, 0x00000000UL, 0x00010000UL) < 0
        || boot_memory_reserve(map, image, end - image) < 0) {
        return -1;
    }

    size_t bytes = pmm_metadata_size(map);
    if (!bytes) return -1;

    uintptr_t candidate = 0x00010000UL;
    uintptr_t limit = BCM7231_BANK0_BASE + BCM7231_BANK0_SIZE;
    while (candidate < limit && bytes <= limit - candidate) {
        uintptr_t next = candidate;
        for (size_t i = 0; i < map->reserved_count; i++) {
            BootRamRange r = map->reserved[i];
            if (candidate < r.base + r.size && candidate + bytes > r.base) {
                uintptr_t after = (r.base + r.size + 4095UL) & ~4095UL;
                if (after > next) next = after;
            }
        }
        if (next == candidate) {
            return pmm_init_mapped(map, candidate,
                                   physical_to_kernel(candidate), bytes);
        }
        candidate = next;
    }
    return -1;
}

void kernel_boot_publish(void) {
    __asm__ volatile("sync" ::: "memory");
}

int platform_devices_discover(const DeviceInfo* info) {
    (void)info;
    return 0;
}

int platform_devices_register_usb(void) {
    return -1;
}

const PlatformDevice* kernel_platform_device(void) {
    return NULL;
}

int platform_hw_rtc_init(const DeviceInfo* info) {
    (void)info;
    return -1;
}

int platform_hw_rtc_read_epoch(uint64_t* out_epoch_seconds) {
    (void)out_epoch_seconds;
    return -1;
}

int platform_hw_rng_init(const DeviceInfo* info) {
    (void)info;
    return -1;
}

size_t platform_hw_rng_read(uint8_t* dst, size_t len) {
    (void)dst;
    (void)len;
    return 0;
}

int platform_iommu_init(const DeviceInfo* info) {
    (void)info;
    return 0;
}

IIommu* iommu_default(void) {
    return NULL;
}
