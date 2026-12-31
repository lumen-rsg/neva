#pragma once

#include "arch_cpu.h"
#include "thread.h"
#include <stdint.h>

// Compile-time upper bound for static arrays.
// Bump this up to support more CPUs — arrays, stacks, and GICR mappings
// all scale automatically from this single constant.
#define MAX_CPUS 8

typedef struct CpuLocal {
    // Hot per-trap/IRQ fields packed into cache line 0 (bytes 0..55 on 64-bit).
    // cpu_id MUST stay at offset 0 (boot.S/cpu.c) and retired_thread at offset
    // 16 on 64-bit (vectors.S fast handoff check).
    _Alignas(64) uint32_t cpu_id;
    int         preempt_requested;      // Per-CPU preempt flag
    NevaThread* current_thread;         // Thread currently running on this CPU
    NevaThread* retired_thread;         // Stack handoff pending after stop/switch
    uint32_t    syscall_depth;          // Nonzero while executing an IRQ-unmasked EL0 syscall
    volatile uintptr_t user_access_fixup; // Armed EL1 data-abort recovery PC
    uint64_t    idle_sp;                // Saved SP for idle loop (no thread running)
    volatile uint64_t timer_irq_count;  // This CPU's scheduling-timer interrupts
    // Cold boot/topology fields.
    volatile uint32_t online;           // Set to 1 after CPU finishes init
    volatile uint32_t timer_initialized; // Local timer programmed successfully
    volatile uint32_t timer_verified;   // At least one local timer IRQ was handled
    uint64_t    mpidr;                  // Architectural affinity of this CPU
} CpuLocal;

_Static_assert((sizeof(CpuLocal) % 64U) == 0U, "CpuLocal must be cache-line sized");
#if defined(NEVA_ARCH_ARM64) || defined(__aarch64__)
_Static_assert(sizeof(CpuLocal) == 128U, "boot.S g_cpu_locals stride mismatch");
#endif

// Global per-CPU data array. Extern-accessible for assembly.
extern CpuLocal g_cpu_locals[MAX_CPUS];

// Runtime CPU count (set from DTB parse, capped at MAX_CPUS).
extern uint32_t g_cpu_count;

// Initialize per-CPU data for the given CPU. Sets TPIDR_EL1.
void cpulocal_init(uint32_t cpu_id);

// Returns pointer to this CPU's CpuLocal.
static inline CpuLocal* cpulocal_get(void) {
    return (CpuLocal*)arch_cpu_get_local();
}

// Convenience: current thread on this CPU.
static inline NevaThread* cpulocal_current_thread(void) {
    CpuLocal* cl = cpulocal_get();
    return cl ? cl->current_thread : NULL;
}
