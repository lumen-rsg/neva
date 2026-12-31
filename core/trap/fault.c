#include "trap_internal.h"
#include "arch_cpu.h"
#include "arch_trap.h"
#include "debug.h"
#include "device_resource.h"
#include "panic.h"
#include "signal.h"
#include "signal_runtime.h"
#include "vm_fault.h"

// Outlined cold path so hex-formatting stack buffers and callee-saved register
// spills do not bloat the hot demand-page / COW fault handler frame.
[[gnu::noinline, gnu::cold]] static TrapSyscallResult trap_handle_fatal_user_fault(
    TrapFrame* frame, NevaThread* current, uint64_t syndrome, int override_signal) {
    int fault_signal = override_signal > 0
        ? override_signal : arch_trap_fault_signal(syndrome);
    uintptr_t fault_address = arch_trap_read_fault_address();
    uintptr_t fault_pc = 0;
    uintptr_t fault_fp = 0;
    uintptr_t fault_lr = 0;
    arch_trap_frame_unwind_info(frame, &fault_pc, &fault_lr, &fault_fp);
    LOG_ERROR0("Thread fault\n");
    LOG_ERROR_X("  syndrome=", syndrome);
    LOG_ERROR_X("  class=", arch_trap_syndrome_class(syndrome));
    LOG_ERROR_X("  addr=", fault_address);
    LOG_ERROR_X("  pc=", fault_pc);
    LOG_ERROR_X("  lr=", fault_lr);
    LOG_ERROR_X("  sp=", arch_trap_frame_user_sp(frame));

    if (!current || !current->address_space) {
        panic_from_trap("missing-user-fault-owner", frame, syndrome, fault_address);
    }
    // Use the same locked return path as deferred pager faults. A direct
    // pending scan could select an unrelated signal and skip its PC; a
    // plain exit would also discard the typed termination cause.
    uint64_t flags = scheduler_signal_state_lock();
    current->signals.pending |= 1U << fault_signal;
    current->signals.synchronous |= 1U << fault_signal;
    scheduler_signal_state_unlock(flags);
    return trap_syscall_continue();
}

TrapSyscallResult trap_handle_user_fault(TrapFrame* frame, NevaThread* current,
                                         uint64_t syndrome) {
    int override_signal = 0;
    ArchUserFaultInfo fault_info;
    arch_trap_classify_user_fault(syndrome, &fault_info);

    if (__builtin_expect(
            current && current->address_space && fault_info.is_memory_fault, 1)) {
        uintptr_t fault_addr = arch_trap_read_fault_address();
        NevaThread* leader = thread_process_leader(current);
        int has_device_mappings = current->device_mapping_count != 0U
            || (leader && leader->device_mapping_count != 0U);
        if (__builtin_expect(fault_info.is_data_abort && has_device_mappings, 0)
            && device_resource_handle_mmio_fault(current, frame, fault_addr, syndrome)) {
            return trap_syscall_switch((uint64_t)frame);
        }
        VmAccessType access = fault_info.is_execute
            ? VM_ACCESS_EXECUTE
            : (fault_info.is_write ? VM_ACCESS_WRITE : VM_ACCESS_READ);
        int pager_blocked = 0;
        NevaStatus pager_status = NEVA_STATUS_NOT_FOUND;
        VmFaultResult fault_result = VM_FAULT_INVALID;
        vm_fault_handle_user(current, fault_addr,
                             arch_trap_frame_user_sp(frame), access,
                             &pager_blocked, &pager_status, &fault_result);
        if (__builtin_expect(fault_result == VM_FAULT_RESOLVED
                             && pager_status == NEVA_STATUS_NOT_FOUND, 1)) {
            return trap_syscall_switch((uint64_t)frame);
        }
        if (pager_status == NEVA_STATUS_OK) {
            return trap_syscall_switch(pager_blocked
                ? scheduler_switch((uint64_t)frame)
                : (uint64_t)frame);
        }
        if (pager_status == NEVA_STATUS_WOULD_BLOCK) {
            return trap_syscall_switch(scheduler_switch((uint64_t)frame));
        }
        if (pager_status != NEVA_STATUS_NOT_FOUND
            && pager_status != NEVA_STATUS_ACCESS_DENIED) {
            override_signal = SIGBUS;
        }
        if (fault_result == VM_FAULT_RESOLVED) {
            return trap_syscall_switch((uint64_t)frame);
        }
        if (fault_result == VM_FAULT_RETRY) {
            return trap_syscall_switch(scheduler_switch((uint64_t)frame));
        }
        if (fault_result == VM_FAULT_NO_MEMORY) {
            override_signal = SIGBUS;
        }
    }

    return trap_handle_fatal_user_fault(frame, current, syndrome, override_signal);
}
