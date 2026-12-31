#include "boot_internal.h"
#include "arch_cpu.h"
#include "cpulocal.h"
#include "debug.h"
#include "device_info.h"
#include "device_resource.h"
#include "fault_access.h"
#include "handle.h"
#include "hw_rng.h"
#include "hw_rtc.h"
#include "iommu.h"
#include "irq.h"
#include "irq_controller.h"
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
#include "timekeeping.h"
#include "timer.h"
#include <stddef.h>
#include <stdint.h>

extern void load_vectors(void);
extern void kmalloc_early_init(void);
extern void kmalloc_init_dynamic(void);
extern void scheduler_start(void);
extern void stack_protector_reseed(void);
extern char __end[];

IConsole* g_console = NULL;

#ifdef NEVA_FAULT_ACCESS_SELF_TEST
static void run_fault_access_self_test(void) {
    uint8_t value = 0;
    uint8_t scratch[16] = { 0 };
    uint8_t* unmapped = (uint8_t*)0x50000000UL;
    int load_result = fault_access_load_u8(unmapped, &value);
    int store_result = fault_access_store_u8(unmapped, 0xA5);
    int copy_in_result = fault_access_copy(scratch, unmapped, sizeof(scratch));
    int copy_out_result = fault_access_copy(unmapped, scratch, sizeof(scratch));
    CpuLocal* cpu = cpulocal_get();

    if (load_result == -1 && store_result == -1
        && copy_in_result == -1 && copy_out_result == -1
        && cpu && cpu->user_access_fixup == 0) {
        LOG_INFO0("FAULT_ACCESS_TEST: PASS\n");
    } else {
        LOG_ERROR0("FAULT_ACCESS_TEST: FAIL\n");
    }
}
#endif

static void boot_init_early_core(void) {
    physical_access_init(KERNEL_DIRECT_BASE);
    mmio_access_init(KERNEL_MMIO_BASE);

    cpulocal_init(0);
    g_cpu_locals[0].online = 1;
    kmsg_init();
    kmalloc_early_init();

    g_console = kernel_console_init();
    load_vectors();
    irq_init();

    handle_register(&g_console->base); // Handle 1
    handle_register(system_init());    // Handle 2
}

static void boot_discover_hardware(uintptr_t boot_arg, DeviceInfo* info) {
    (void)platform_boot_discover(boot_arg, info);
    if (info->console_uart_quiet && g_console) {
        console_set_uart_mute(g_console, 1);
    }
    boot_configure_cpu_topology(info);
    LOG_NOTICE0("booting neva microkernel...\n");
    LOG_INFO0("free-list allocator ready..\n");
    platform_log_boot_info(info);
    LOG_NOTICE_U("smp: cpu count=", g_cpu_count);
}

static void boot_init_memory(const DeviceInfo* info) {
    const KernelPlatform* platform = kernel_platform();
    uintptr_t ram_base = (info->valid && info->ram_base != 0)
        ? info->ram_base : platform->fallback_ram_base;
    size_t ram_size = (info->valid && info->ram_size != 0)
        ? info->ram_size : platform->fallback_ram_size;

    if (NEVA_KERNEL_PROBE || platform->require_boot_memory_map) {
        static BootMemoryMap memory;
        if (kernel_boot_memory(info, &memory) < 0) {
            panic_now("kernel-boot-memory");
        }
        LOG_INFO_U("KERNEL_PROBE: RAM banks=", memory.bank_count);
        LOG_INFO_U("KERNEL_PROBE: free pages=", pmm_free_count());
        mmu_init_boot_map(&memory);
    } else {
        if (ram_base != platform->fallback_ram_base || (uint64_t)ram_size > (8ULL << 30)) {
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
    scheduler_init_reaper();
}

static void boot_init_platform_services(const DeviceInfo* info) {
    if (!NEVA_KERNEL_PROBE) {
        (void)platform_iommu_init(info);
        device_resource_init_empty();
        if (platform_devices_discover(info) < 0) {
            panic_now("platform-device-reset");
        }
    }

    if (irq_controller_init() < 0) panic_now("kernel-irq-controller-init");
    if (kernel_console_enable_rx_irq() < 0) {
        LOG_ERROR0("Console RX interrupt initialization failed.\n");
    }

    timer_init();
    LOG_INFO0("generic timer initialized.\n");

    uint64_t rtc_epoch = 0;
    if (platform_hw_rtc_init(info) == 0 && platform_hw_rtc_read_epoch(&rtc_epoch) == 0) {
        if (timekeeping_set_realtime_anchor(rtc_epoch) == 0) {
            LOG_INFO0("pl031 rtc initialized.\n");
        }
    }

    prng_seed(arch_counter_read());
    uint64_t boot_entropy[8] = {
        arch_counter_read(),
        arch_virtual_counter_read(),
        arch_counter_frequency(),
        rtc_epoch,
        (uint64_t)info->ram_base,
        (uint64_t)info->ram_size,
        ((uint64_t)info->cpu_count << 32) | (uint64_t)(uintptr_t)info->platform_handle,
        arch_cpu_affinity_id(),
    };
    prng_mix_entropy((const uint8_t*)boot_entropy, sizeof(boot_entropy));
    if (!NEVA_KERNEL_PROBE
        && platform_hw_rng_init(info) == 0
        && prng_attach_hw_rng(platform_hw_rng_read) == 0) {
        LOG_INFO0("csprng: hardware entropy source attached\n");
    } else if (!NEVA_KERNEL_PROBE) {
        LOG_WARN0("csprng: hardware entropy source unavailable; using timer/RTC mix\n");
    }
    uint64_t post_counter = arch_counter_read();
    prng_mix_entropy((const uint8_t*)&post_counter, sizeof(post_counter));
}

static void boot_finish_smp_and_schedule(const DeviceInfo* info) {
    pmm_enable_smp();
    kernel_boot_publish();
    boot_start_secondaries(info);
    scheduler_start();
}

__attribute__((used, no_stack_protector)) void kmain(uintptr_t boot_arg) {
    boot_init_early_core();

    static DeviceInfo info;
    boot_discover_hardware(boot_arg, &info);
    system_set_reset_method(info.reset_method);

    boot_init_memory(&info);
    boot_init_platform_services(&info);
    // Refresh the kernel stack canary from the HW-RNG-seeded CSPRNG while
    // single-core with IRQs off and no active guarded caller frame.
    stack_protector_reseed();

    if (NEVA_KERNEL_PROBE) {
        LOG_INFO0("KERNEL_PROBE: production MMU/PMM/IRQ/timer ready; no user services\n");
        kernel_probe_prepare(g_console, info.reset_method);
        boot_finish_smp_and_schedule(&info);
    }

    boot_launch_initial_service(&info);
    boot_finish_smp_and_schedule(&info);

    while (1) arch_cpu_wait_event();
}
