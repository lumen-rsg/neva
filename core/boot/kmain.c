#include "boot_internal.h"
#include "arch_cpu.h"
#include "cpulocal.h"
#include "debug.h"
#include "device_resource.h"
#include "dtb.h"
#include "fault_access.h"
#include "gic.h"
#include "handle.h"
#include "hw_rng.h"
#include "irq.h"
#include "kernel_address.h"
#include "kernel_platform.h"
#include "kmsg.h"
#include "mmu.h"
#include "panic.h"
#include "physical_access.h"
#include "pmm.h"
#include "prng.h"
#include "system.h"
#include "thread.h"
#include "timer.h"
#include <stddef.h>
#include <stdint.h>

extern void load_vectors(void);
extern void kmalloc_early_init(void);
extern void kmalloc_init_dynamic(void);
extern void scheduler_start(void);
extern char __end[];

IConsole* g_console = NULL;

#ifdef NEVA_FAULT_ACCESS_SELF_TEST
static void run_fault_access_self_test(void) {
    uint8_t value = 0;
    uint8_t* unmapped = (uint8_t*)0x50000000UL;
    int load_result = fault_access_load_u8(unmapped, &value);
    int store_result = fault_access_store_u8(unmapped, 0xA5);
    CpuLocal* cpu = cpulocal_get();

    if (load_result == -1 && store_result == -1
        && cpu && cpu->user_access_fixup == 0) {
        LOG_INFO0("FAULT_ACCESS_TEST: PASS\n");
    } else {
        LOG_ERROR0("FAULT_ACCESS_TEST: FAIL\n");
    }
}
#endif

static uintptr_t boot_init_early_core(uintptr_t dtb_base) {
    physical_access_init(KERNEL_DIRECT_BASE);
    mmio_access_init(KERNEL_MMIO_BASE);
    if (dtb_base) dtb_base = (uintptr_t)physical_to_kernel(dtb_base);

    cpulocal_init(0);
    g_cpu_locals[0].online = 1;
    kmsg_init();
    kmalloc_early_init();

    g_console = kernel_console_init();
    load_vectors();
    irq_init();

    handle_register(&g_console->base); // Handle 1
    handle_register(system_init());    // Handle 2

    LOG_INFO0("booting neva microkernel...\n");
    LOG_INFO0("free-list allocator ready..\n");
    return dtb_base;
}

static uintptr_t boot_scan_fdt_fallback(uintptr_t dtb_base) {
    if (dtb_base != 0) return dtb_base;
    uintptr_t scan = (uintptr_t)physical_to_kernel(kernel_image_to_physical(__end));
    scan = (scan + 3) & ~3UL;
    for (uintptr_t addr = scan; addr < scan + 0x100000; addr += 4) {
        if (*(volatile uint32_t*)addr == 0xEDFE0DD0U) {
            return addr;
        }
    }
    return 0;
}

static int boot_discover_hardware(uintptr_t* dtb_base, DtbInfo* hw) {
    *dtb_base = boot_scan_fdt_fallback(*dtb_base);
    int has_dtb = (*dtb_base != 0) ? dtb_parse(*dtb_base, hw) : -1;
    boot_configure_cpu_topology(hw, has_dtb);
    LOG_INFO_U("smp: cpu count=", g_cpu_count);
    return has_dtb;
}

static void boot_init_memory(uintptr_t dtb_base, DtbInfo* hw, int has_dtb) {
    const KernelPlatform* platform = kernel_platform();
    uintptr_t ram_base = (has_dtb == 0 && hw->ram_base != 0)
        ? hw->ram_base : platform->fallback_ram_base;
    size_t ram_size = (has_dtb == 0 && hw->ram_size != 0)
        ? hw->ram_size : platform->fallback_ram_size;

    if (NEVA_KERNEL_PROBE || platform->require_boot_memory_map) {
        if (has_dtb != 0 || hw->gicd_base != platform->gicd
            || hw->gicr_base != platform->gicr
            || hw->gicd_size != platform->gicd_size
            || hw->gicr_size < platform->gicr_size
            || hw->timer_intid != 30) {
            panic_now("kernel-platform-resources");
        }
        static BootMemoryMap memory;
        if (kernel_boot_memory(dtb_base, hw, &memory) < 0) {
            panic_now("kernel-boot-memory");
        }
        LOG_INFO_U("KERNEL_PROBE: RAM banks=", memory.bank_count);
        LOG_INFO_U("KERNEL_PROBE: free pages=", pmm_free_count());
        mmu_init_boot_map(&memory);
    } else {
        if (ram_base != platform->fallback_ram_base || ram_size > (1UL << 30)) {
            panic_now("bootstrap-ram-range");
        }
        pmm_init(ram_base, ram_size, kernel_image_to_physical(__end));
        mmu_init(ram_base, ram_size);
    }

    if (mmu_verify_kernel_layout() < 0) panic_now("high-kernel-layout");
    LOG_INFO_U("MMU_HIGH_LAYOUT: cpu verified ", 0);

#ifdef NEVA_PANIC_SELF_TEST
    *(volatile uint64_t*)0x30000000UL = 1;
#endif
#ifdef NEVA_FAULT_ACCESS_SELF_TEST
    run_fault_access_self_test();
#endif

    kmalloc_init_dynamic();
}

static void boot_init_platform_services(const DtbInfo* hw, int has_dtb) {
    if (!NEVA_KERNEL_PROBE) {
        device_resource_init_empty();
        if (platform_devices_discover(has_dtb == 0 ? hw : NULL) < 0) {
            panic_now("platform-device-reset");
        }
    }

    if (gic_init() < 0) panic_now("kernel-gic-init");
    LOG_INFO0("GICv3 initialized.\n");
    if (kernel_console_enable_rx_irq() < 0) {
        LOG_ERROR0("Console RX interrupt initialization failed.\n");
    }

    timer_init();
    LOG_INFO0("generic timer initialized.\n");

    prng_seed(arch_counter_read());
    if (!NEVA_KERNEL_PROBE
        && platform_hw_rng_init(has_dtb == 0 ? hw : NULL) == 0
        && prng_attach_hw_rng(platform_hw_rng_read) == 0) {
        LOG_INFO0("csprng: hardware entropy source attached\n");
    }
}

static void boot_finish_smp_and_schedule(const DtbInfo* hw) {
    pmm_enable_smp();
    kernel_boot_publish();
    boot_start_secondaries(hw);
    scheduler_start();
}

void kmain(uintptr_t dtb_base) {
    dtb_base = boot_init_early_core(dtb_base);

    static DtbInfo hw;
    int has_dtb = boot_discover_hardware(&dtb_base, &hw);

    boot_init_memory(dtb_base, &hw, has_dtb);
    boot_init_platform_services(&hw, has_dtb);

    if (NEVA_KERNEL_PROBE) {
        LOG_INFO0("KERNEL_PROBE: production MMU/PMM/GIC/timer ready; no user services\n");
        kernel_probe_prepare(g_console, (PsciConduit)hw.psci_conduit);
        boot_finish_smp_and_schedule(&hw);
    }

    boot_launch_initial_service(&hw);
    boot_finish_smp_and_schedule(&hw);

    while (1) arch_cpu_wait_event();
}
