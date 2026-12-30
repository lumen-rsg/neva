#include "cpulocal.h"
#include "arch_cpu.h"

CpuLocal g_cpu_locals[MAX_CPUS];
uint32_t g_cpu_count = 1;  // Default to 1 CPU until DTB is parsed

// boot.S uses this stride before C initialization is available.
#if defined(UINTPTR_MAX) && UINTPTR_MAX == 0xFFFFFFFFUL
static_assert(sizeof(CpuLocal) == 64, "MIPS32 CpuLocal size");
#else
static_assert(sizeof(CpuLocal) == 128, "update boot.S CpuLocal stride");
#endif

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
    cl->syscall_depth = 0U;

    cl->mpidr = arch_cpu_read_id();
    arch_cpu_set_local(cl);
}
