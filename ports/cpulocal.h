#pragma once

#include "thread.h"
#include <stdint.h>

// Compile-time upper bound for static arrays.
// Bump this up to support more CPUs — arrays, stacks, and GICR mappings
// all scale automatically from this single constant.
#define MAX_CPUS 4

typedef struct CpuLocal {
    uint32_t    cpu_id;
    uint32_t    online;            // Set to 1 after CPU finishes init
    NevaThread* current_thread;    // Thread currently running on this CPU
    uint64_t    idle_sp;           // Saved SP for idle loop (no thread running)
    int         preempt_requested; // Per-CPU preempt flag
    volatile uintptr_t user_access_fixup; // Armed EL1 data-abort recovery PC
} CpuLocal;

// Global per-CPU data array. Extern-accessible for assembly.
extern CpuLocal g_cpu_locals[MAX_CPUS];

// Runtime CPU count (set from DTB parse, capped at MAX_CPUS).
extern uint32_t g_cpu_count;

// Initialize per-CPU data for the given CPU. Sets TPIDR_EL1.
void cpulocal_init(uint32_t cpu_id);

// Returns pointer to this CPU's CpuLocal (reads TPIDR_EL1).
static inline CpuLocal* cpulocal_get(void) {
    uint64_t val;
    __asm__ volatile("mrs %0, tpidr_el1" : "=r"(val));
    return (CpuLocal*)val;
}

// Convenience: current thread on this CPU.
static inline NevaThread* cpulocal_current_thread(void) {
    CpuLocal* cl = cpulocal_get();
    return cl ? cl->current_thread : NULL;
}
