#include "trap_internal.h"
#include "arch_cpu.h"
#include "arch_trap.h"
#include "cpulocal.h"
#include "neva_abi.h"
#include "panic.h"
#include "signal_runtime.h"

extern volatile int g_scheduler_active;

[[noreturn]] __attribute__((used)) void handle_unhandled_trap(TrapFrame* frame) {
    uint64_t syndrome = arch_trap_read_syndrome();
    uintptr_t fault_address = arch_trap_read_fault_address();
    panic_from_trap("unhandled-exception", frame, syndrome, fault_address);
}

// Non-blocking O(1) leaf syscalls finish in a few dozen cycles; skipping
// IRQ unmask/remask + syscall_depth RMW saves 2 serializing DAIF writes and
// 2 per-CPU reads per syscall with zero IRQ-latency impact.
static inline int syscall_is_fast_leaf(uint64_t nr) {
    return nr == SYS_GETPID || nr == SYS_GETTID
        || nr == SYS_GETUID || nr == SYS_GETGID
        || nr == SYS_GETEUID || nr == SYS_GETEGID
        || nr == SYS_SET_TID_ADDRESS || nr == SYS_SET_TLS_BASE
        || nr == SYS_HANDLE_GET_FLAGS || nr == SYS_HANDLE_SET_FLAGS
        || nr == SYS_SPAWN || nr == SYS_SPAWN_WITH_CONSOLE;
}

static inline uint64_t dispatch_el0_syscall(TrapFrame* frame, CpuLocal* cpu) {
    NevaThread* current = cpu ? cpu->current_thread : NULL;
    uint64_t syscall_nr = frame->x[8];

    // Ultra-fast leaf identity syscalls: zero extra function calls, zero DAIF
    // transitions, zero syscall_depth RMW.
    if (syscall_nr == SYS_GETPID) {
        frame->x[0] = current ? current->tgid : 0;
        return (uint64_t)frame;
    }
    if (syscall_nr == SYS_GETTID) {
        frame->x[0] = current ? current->id : 0;
        return (uint64_t)frame;
    }
    if (syscall_nr == SYS_GETUID) {
        frame->x[0] = (uint64_t)thread_cred_snapshot(current).uid;
        return (uint64_t)frame;
    }
    if (syscall_nr == SYS_GETGID) {
        frame->x[0] = (uint64_t)thread_cred_snapshot(current).gid;
        return (uint64_t)frame;
    }
    if (syscall_nr == SYS_GETEUID) {
        frame->x[0] = (uint64_t)thread_cred_snapshot(current).euid;
        return (uint64_t)frame;
    }
    if (syscall_nr == SYS_GETEGID) {
        frame->x[0] = (uint64_t)thread_cred_snapshot(current).egid;
        return (uint64_t)frame;
    }

    int unmask_irqs = !syscall_is_fast_leaf(syscall_nr)
        && arch_trap_supports_irq_unmasked_syscall()
        && g_scheduler_active && cpu != NULL;
    if (unmask_irqs) {
        cpu->syscall_depth++;
        arch_irq_enable();
    }
    TrapSyscallResult res = trap_dispatch_syscall(frame, current);
    if (unmask_irqs) {
        arch_irq_disable();
        cpu = cpulocal_get();
        if (cpu && cpu->syscall_depth > 0U) {
            cpu->syscall_depth--;
        }
    }
    if (res.switched) return res.next_sp;
    if (unmask_irqs && cpu && cpu->preempt_requested
        && g_scheduler_active && cpu->current_thread) {
        cpu->preempt_requested = 0;
        return scheduler_switch((uint64_t)frame);
    }
    return (uint64_t)frame;
}

// Dedicated EL0 synchronous trap entry (invoked directly by the Lower-EL AArch64
// vector in boot/vectors.S). Statically eliminates kernel-abort and EL checks.
__attribute__((used)) uint64_t handle_el0_sync_trap(TrapFrame* frame) {
    uint64_t syndrome = arch_trap_read_syndrome();
    CpuLocal* cpu = cpulocal_get();
    if (__builtin_expect(arch_trap_is_syscall(syndrome), 1)) {
        return dispatch_el0_syscall(frame, cpu);
    }
    TrapSyscallResult res = trap_handle_user_fault(
        frame, cpu ? cpu->current_thread : NULL, syndrome);
    if (res.switched) return res.next_sp;
    return (uint64_t)frame;
}

__attribute__((used)) uint64_t handle_sync_trap(TrapFrame* frame) {
    uint64_t syndrome = arch_trap_read_syndrome();

    // A data abort raised by an explicitly armed boundary access is an EFAULT,
    // not a kernel panic. Only current-mode data aborts are recoverable, and
    // the per-CPU target is cleared before returning to the fixup label.
    if (arch_trap_is_kernel_data_abort(syndrome)) {
        CpuLocal* cpu = cpulocal_get();
        uintptr_t fixup = cpu ? cpu->user_access_fixup : 0;
        if (fixup != 0) {
            cpu->user_access_fixup = 0;
            arch_trap_frame_set_pc(frame, fixup);
            return (uint64_t)frame;
        }
    }

    int is_syscall = arch_trap_is_syscall(syndrome);

    // Detect kernel-mode faults — if the fault happened in kernel code (not
    // user syscall), trying to call scheduler_kill_current() would self-deadlock
    // if g_sched_lock is already held. Panic with diagnostics instead.
    if (!is_syscall && arch_trap_frame_is_kernel(frame)) {
        uintptr_t fault_address = arch_trap_read_fault_address();
        panic_from_trap("kernel-sync-fault", frame, syndrome, fault_address);
    }

    CpuLocal* cpu = cpulocal_get();
    if (is_syscall) {
        if (arch_trap_frame_is_user(frame)) {
            return dispatch_el0_syscall(frame, cpu);
        }
        TrapSyscallResult res = trap_dispatch_syscall(
            frame, cpu ? cpu->current_thread : NULL);
        if (res.switched) return res.next_sp;
    } else {
        TrapSyscallResult res = trap_handle_user_fault(
            frame, cpu ? cpu->current_thread : NULL, syndrome);
        if (res.switched) return res.next_sp;
    }

    return (uint64_t)frame;
}
