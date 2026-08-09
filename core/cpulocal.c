#include "cpulocal.h"

CpuLocal g_cpu_locals[MAX_CPUS];
uint32_t g_cpu_count = 1;  // Default to 1 CPU until DTB is parsed

// boot.S uses this stride before C initialization is available.
static_assert(sizeof(CpuLocal) == 72, "update boot.S CpuLocal stride");

void cpulocal_init(uint32_t cpu_id) {
    CpuLocal* cl = &g_cpu_locals[cpu_id];
    cl->cpu_id = cpu_id;
    cl->online = 0;
    cl->current_thread = NULL;
    cl->idle_sp = 0;
    cl->preempt_requested = 0;
    cl->user_access_fixup = 0;
    cl->timer_irq_count = 0;
    cl->timer_initialized = 0;
    cl->timer_verified = 0;
    cl->retired_thread = NULL;

    // Read our MPIDR affinity for reference
    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(cl->mpidr));

    // Wire TPIDR_EL1 to this CPU's CpuLocal
    __asm__ volatile("msr tpidr_el1, %0" : : "r"((uint64_t)cl) : "memory");
}
