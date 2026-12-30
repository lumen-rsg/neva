#include "trap_internal.h"
#include "arch_cpu.h"
#include "arch_trap.h"
#include "cpulocal.h"
#include "panic.h"
#include "signal_runtime.h"

[[noreturn]] void handle_unhandled_trap(TrapFrame* frame) {
    uint64_t syndrome = arch_trap_read_syndrome();
    uintptr_t fault_address = arch_trap_read_fault_address();
    panic_from_trap("unhandled-exception", frame, syndrome, fault_address);
}

uint64_t handle_sync_trap(TrapFrame* frame) {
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

    // Detect kernel-mode faults — if the fault happened in kernel code (not
    // user syscall), trying to call scheduler_kill_current() would self-deadlock
    // if g_sched_lock is already held. Panic with diagnostics instead.
    if (!arch_trap_is_syscall(syndrome) && arch_trap_frame_is_kernel(frame)) {
        uintptr_t fault_address = arch_trap_read_fault_address();
        panic_from_trap("kernel-sync-fault", frame, syndrome, fault_address);
    }

    if (arch_trap_is_syscall(syndrome)) {
        extern volatile int g_scheduler_active;
        CpuLocal* cpu = cpulocal_get();
        int unmask_irqs = arch_trap_supports_irq_unmasked_syscall()
            && arch_trap_frame_is_user(frame)
            && g_scheduler_active && cpu != NULL;
        if (unmask_irqs) {
            cpu->syscall_depth++;
            arch_irq_enable();
        }
        TrapSyscallResult res = trap_dispatch_syscall(frame);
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
    } else {
        TrapSyscallResult res = trap_handle_user_fault(frame, syndrome);
        if (res.switched) return res.next_sp;
    }

    return (uint64_t)frame;
}
