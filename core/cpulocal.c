#include "cpulocal.h"
#include "arch_cpu.h"

__attribute__((used)) CpuLocal g_cpu_locals[MAX_CPUS];
uint32_t g_cpu_count = 1;  // Default to 1 CPU until DTB is parsed

// boot.S and vectors.S rely on these exact layout offsets before/outside C.
static_assert(__builtin_offsetof(CpuLocal, cpu_id) == 0U,
              "boot.S/cpu.c expects CpuLocal.cpu_id at offset 0");
#if defined(UINTPTR_MAX) && UINTPTR_MAX == 0xFFFFFFFFUL
static_assert(sizeof(CpuLocal) == 64, "MIPS32 CpuLocal size");
#else
static_assert(sizeof(CpuLocal) == 128, "update boot.S CpuLocal stride");
static_assert(__builtin_offsetof(CpuLocal, retired_thread) == 16U,
              "update vectors.S CpuLocal.retired_thread offset");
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

    cl->mpidr = arch_cpu_affinity_id();
    arch_cpu_set_local(cl);
}
