#include "boot_internal.h"
#include "arch_cpu.h"
#include "cpulocal.h"
#include "debug.h"
#include "gic.h"
#include "irq.h"
#include "kernel_address.h"
#include "mmu.h"
#include "panic.h"
#include "psci.h"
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

void boot_configure_cpu_topology(DtbInfo* hw, int has_dtb) {
    g_cpu_count = 1;
    if (has_dtb != 0 || hw->cpu_count == 0) {
        LOG_WARN0("smp: no valid DTB topology; keeping boot CPU only.\n");
        return;
    }

    uint64_t boot_mpidr = arch_cpu_affinity_id();
    uint32_t boot_slot = hw->cpu_count;
    for (uint32_t i = 0; i < hw->cpu_count; i++) {
        if (hw->cpu_mpidr[i] == boot_mpidr) {
            boot_slot = i;
            break;
        }
    }
    if (boot_slot == hw->cpu_count) {
        LOG_ERROR_X("smp: boot MPIDR absent from DTB ", boot_mpidr);
        return;
    }

    if (boot_slot != 0) {
        uint64_t saved_mpidr = hw->cpu_mpidr[0];
        uint32_t saved_method = hw->cpu_enable_method[0];
        hw->cpu_mpidr[0] = hw->cpu_mpidr[boot_slot];
        hw->cpu_enable_method[0] = hw->cpu_enable_method[boot_slot];
        hw->cpu_mpidr[boot_slot] = saved_mpidr;
        hw->cpu_enable_method[boot_slot] = saved_method;
    }

    if (hw->cpu_count > MAX_CPUS) {
        LOG_WARN_U("smp: topology exceeds kernel CPU capacity ", hw->cpu_count);
        g_cpu_count = MAX_CPUS;
    } else {
        g_cpu_count = hw->cpu_count;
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

static int start_secondary_cpu(const DtbInfo* hw, uint32_t cpu_id) {
    if (hw->cpu_enable_method[cpu_id] != DTB_CPU_ENABLE_PSCI) {
        LOG_ERROR_U("smp: unsupported enable method for cpu ", cpu_id);
        return -1;
    }

    LOG_INFO_U("smp: starting cpu ", cpu_id);
    arch_memory_barrier_store();
    int64_t result = psci_cpu_on((PsciConduit)hw->psci_conduit,
                                 hw->cpu_mpidr[cpu_id],
                                 kernel_image_to_physical(secondary_entry),
                                 cpu_id);
    if (result != PSCI_SUCCESS && result != PSCI_ON_PENDING
        && result != PSCI_ALREADY_ON) {
        LOG_ERROR_U("smp: PSCI CPU_ON failed for cpu ", cpu_id);
        return -1;
    }

    if (!wait_for_flag_ms(&g_cpu_locals[cpu_id].online, 1000)) {
        LOG_ERROR_U("smp: secondary timed out ", cpu_id);
        return -1;
    }
    LOG_INFO_U("timer: cpu verified ", cpu_id);
    return 0;
}

// Start each DTB-selected CPU with PSCI and wait until its local architectural
// timer has delivered an interrupt. CPUs that fail either gate remain offline.
void boot_start_secondaries(const DtbInfo* hw) {
    verify_primary_timer();

    if (g_cpu_count <= 1) {
        LOG_INFO0("smp: single cpu.\n");
        LOG_INFO_U("smp: online cpus=", 1);
        return;
    }

    uint32_t online_count = 1;
    for (uint32_t i = 1; i < g_cpu_count; i++) {
        if (start_secondary_cpu(hw, i) == 0) {
            online_count++;
        }
    }
    LOG_INFO_U("smp: online cpus=", online_count);
}

// Secondary CPU entry point. Called from boot assembly after per-CPU stack setup.
void kmain_secondary(uint32_t cpu_id) {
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

    if (gic_init_cpu() < 0) {
        LOG_ERROR_U("smp: GIC redistributor missing for cpu ", cpu_id);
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
