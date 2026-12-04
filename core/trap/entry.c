#include "trap_internal.h"
#include "cpulocal.h"
#include "panic.h"
#include "signal_runtime.h"

[[noreturn]] void handle_unhandled_trap(TrapFrame* frame) {
    uint64_t esr;
    uint64_t far;
    __asm__ volatile("mrs %0, esr_el1" : "=r"(esr));
    __asm__ volatile("mrs %0, far_el1" : "=r"(far));
    panic_from_trap("unhandled-exception", frame, esr, far);
}

uint64_t handle_sync_trap(TrapFrame* frame) {
    uint64_t esr;
    __asm__ volatile("mrs %0, esr_el1" : "=r"(esr));
    uint32_t exception_class = esr >> 26;

    // A data abort raised by an explicitly armed boundary access is an EFAULT,
    // not a kernel panic. Only current-EL data aborts are recoverable, and the
    // per-CPU target is cleared before returning to the assembly fixup label.
    if (exception_class == 0x25) {
        CpuLocal* cpu = cpulocal_get();
        uintptr_t fixup = cpu ? cpu->user_access_fixup : 0;
        if (fixup != 0) {
            cpu->user_access_fixup = 0;
            frame->elr_el1 = fixup;
            return (uint64_t)frame;
        }
    }

    // Detect EL1 faults — if the fault happened in kernel code (not user SVC),
    // trying to call scheduler_kill_current() would self-deadlock if g_sched_lock
    // is already held.  Panic with diagnostics instead.
    if (exception_class != 0x15) {
        uint64_t spsr = frame->spsr_el1;
        uint64_t el = spsr & 0xF;  // M[3:0]: 0=EL0t, 4=EL1t, 5=EL1h
        if (el == 4 || el == 5) {
            uint64_t far;
            __asm__ volatile("mrs %0, far_el1" : "=r"(far));
            panic_from_trap("el1-sync-fault", frame, esr, far);
        }
    }

    if (exception_class == 0x15) { // SVC
        TrapSyscallResult res = trap_dispatch_syscall(frame);
        if (res.switched) return res.next_sp;
    } else {
        TrapSyscallResult res = trap_handle_user_fault(frame, esr);
        if (res.switched) return res.next_sp;
    }

    return signal_prepare_user_return(frame);
}
