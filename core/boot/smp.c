#include "boot_internal.h"
#include "arch_cpu.h"
#include "cpulocal.h"
#include "debug.h"
#include "irq.h"
#include "irq_controller.h"
#include "kernel_address.h"
#include "mmu.h"
#include "panic.h"
#include "thread.h"
#include "timekeeping.h"
#include "timer.h"
#include <stdint.h>

extern void load_vectors(void);
extern char secondary_entry[];

static int wait_for_flag_ms(const volatile uint32_t* flag, uint64_t timeout_ms) {
    uint64_t deadline = timekeeping_deadline_after_ms(timeout_ms);
    while (!*flag
           && !timekeeping_deadline_reached(timekeeping_monotonic_ticks(),
                                            deadline)) {
        arch_cpu_wait_event();
    }
    return *flag != 0;
}

void boot_configure_cpu_topology(DeviceInfo* info) {
    g_cpu_count = 1;
    if (!info || !info->valid || info->cpu_count == 0) {
        LOG_WARN0("smp: no valid platform topology; keeping boot CPU only.\n");
        return;
    }

    uint64_t boot_cpu_id = arch_cpu_affinity_id();
    uint32_t boot_slot = info->cpu_count;
    for (uint32_t i = 0; i < info->cpu_count; i++) {
        if (info->cpu_ids[i] == boot_cpu_id) {
            boot_slot = i;
            break;
        }
    }
    if (boot_slot == info->cpu_count) {
        LOG_ERROR_X("smp: boot CPU ID absent from platform topology ", boot_cpu_id);
        return;
    }

    if (boot_slot != 0) {
        uint64_t saved_id = info->cpu_ids[0];
        uint8_t saved_startable = info->cpu_startable[0];
        info->cpu_ids[0] = info->cpu_ids[boot_slot];
        info->cpu_startable[0] = info->cpu_startable[boot_slot];
        info->cpu_ids[boot_slot] = saved_id;
        info->cpu_startable[boot_slot] = saved_startable;
    }

    if (info->cpu_count > MAX_CPUS) {
        LOG_WARN_U("smp: topology exceeds kernel CPU capacity ", info->cpu_count);
        g_cpu_count = MAX_CPUS;
    } else {
        g_cpu_count = info->cpu_count;
    }
}

static void verify_primary_timer(void) {
    irq_enable();
    if (!wait_for_flag_ms(&g_cpu_locals[0].timer_verified, 1000)) {
        LOG_ERROR0("timer: verification timed out on boot cpu.\n");
    } else {
        LOG_INFO_U("timer: cpu verified ", 0);
    }
}

// Launch all platform-selected secondary CPUs in parallel while primary CPU 0
// verifies its own timer tick simultaneously, then wait on a single online
// barrier (NV-H05: cuts SMP8 bringup from ~35 ms to ~5 ms).
void boot_start_secondaries(const DeviceInfo* info) {
    if (g_cpu_count <= 1) {
        verify_primary_timer();
        LOG_INFO0("smp: single cpu.\n");
        LOG_INFO_U("smp: online cpus=", 1);
        return;
    }

    irq_enable();

    uint8_t started[MAX_CPUS] = { 0 };
    uint32_t started_count = 0;
    uintptr_t entry_phys = kernel_image_to_physical(secondary_entry);
    arch_memory_barrier_store();

    for (uint32_t i = 1; i < g_cpu_count; i++) {
        if (!info->cpu_startable[i]) {
            LOG_ERROR_U("smp: unsupported enable method for cpu ", i);
            continue;
        }
        LOG_INFO_U("smp: starting cpu ", i);
        if (platform_cpu_start(info, info->cpu_ids[i], entry_phys, i) < 0) {
            LOG_ERROR_U("smp: CPU start failed for cpu ", i);
            continue;
        }
        started[i] = 1U;
        started_count++;
    }

    uint64_t deadline = timekeeping_deadline_after_ms(1000);
    while (!timekeeping_deadline_reached(timekeeping_monotonic_ticks(), deadline)) {
        int all_ready = __atomic_load_n(&g_cpu_locals[0].timer_verified,
                                        __ATOMIC_ACQUIRE) != 0U;
        if (all_ready && started_count > 0U) {
            for (uint32_t i = 1; i < g_cpu_count; i++) {
                if (started[i]
                    && __atomic_load_n(&g_cpu_locals[i].online, __ATOMIC_ACQUIRE) == 0U) {
                    all_ready = 0;
                    break;
                }
            }
        }
        if (all_ready) break;
        arch_cpu_wait_event();
    }

    if (!__atomic_load_n(&g_cpu_locals[0].timer_verified, __ATOMIC_ACQUIRE)) {
        LOG_ERROR0("timer: verification timed out on boot cpu.\n");
    } else {
        LOG_INFO_U("timer: cpu verified ", 0);
    }

    uint32_t online_count = 1;
    for (uint32_t i = 1; i < g_cpu_count; i++) {
        if (!started[i]) continue;
        if (!__atomic_load_n(&g_cpu_locals[i].online, __ATOMIC_ACQUIRE)) {
            LOG_ERROR_U("smp: secondary timed out ", i);
        } else {
            LOG_INFO_U("timer: cpu verified ", i);
            online_count++;
        }
    }
    LOG_INFO_U("smp: online cpus=", online_count);
}

// Secondary CPU entry point. Called from boot assembly after per-CPU stack setup.
__attribute__((used)) void kmain_secondary(uint32_t cpu_id) {
    if (cpu_id == 0 || cpu_id >= g_cpu_count) {
        while (1) arch_cpu_wait_event();
    }

    cpulocal_init(cpu_id);
    mmu_enable_secondary();
    load_vectors();

    if (mmu_verify_kernel_layout() < 0) {
        panic_now("secondary-high-kernel-layout");
    }
    LOG_INFO_U("MMU_HIGH_LAYOUT: cpu verified ", cpu_id);

    if (irq_controller_init_cpu() < 0) {
        LOG_ERROR_U("smp: IRQ controller init failed for cpu ", cpu_id);
        while (1) arch_cpu_wait_event();
    }
    if (timer_init_cpu() < 0) {
        while (1) arch_cpu_wait_event();
    }

    irq_enable();
    if (!wait_for_flag_ms(&g_cpu_locals[cpu_id].timer_verified, 1000)) {
        LOG_ERROR_U("timer: verification timed out on cpu ", cpu_id);
        while (1) arch_cpu_wait_event();
    }

    g_cpu_locals[cpu_id].online = 1;
    arch_memory_barrier_store();
    arch_cpu_send_event();

    scheduler_idle();
    __builtin_unreachable();
}
