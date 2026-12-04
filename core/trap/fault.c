#include "trap_internal.h"
#include "arm64_fault.h"
#include "debug.h"
#include "device_resource.h"
#include "panic.h"
#include "signal.h"
#include "signal_runtime.h"
#include "vm_fault.h"

TrapSyscallResult trap_handle_user_fault(TrapFrame* frame, uint64_t esr) {
    uint32_t exception_class = esr >> 26;
    NevaThread* current = scheduler_current_thread();
    int fault_signal = arm64_fault_signal(esr);

    if (current && current->address_space
        && (exception_class == 0x20 || exception_class == 0x24)) {
        uint64_t far;
        __asm__ volatile("mrs %0, far_el1" : "=r"(far));
        uint32_t fault_status = (uint32_t)(esr & 0x3FU);
        int translation_access_or_permission = (fault_status >= 0x04U
                                                 && fault_status <= 0x0FU);
        if (translation_access_or_permission) {
            if (exception_class == 0x24
                && device_resource_handle_mmio_fault(
                    current, frame, (uintptr_t)far, esr)) {
                return trap_syscall_switch((uint64_t)frame);
            }
            VmAccessType access = exception_class == 0x20
                ? VM_ACCESS_EXECUTE
                : ((esr & (1ULL << 6)) != 0
                    ? VM_ACCESS_WRITE : VM_ACCESS_READ);
            int pager_blocked = 0;
            NevaStatus pager_status = vm_fault_admit_pager(
                current, (uintptr_t)far, access, &pager_blocked);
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
                fault_signal = SIGBUS;
            }
            VmFaultResult fault_result = vm_fault_resolve(
                current->address_space, (uintptr_t)far, access);
            if (fault_result == VM_FAULT_RESOLVED) {
                return trap_syscall_switch((uint64_t)frame);
            }
            if (fault_result == VM_FAULT_RETRY) {
                return trap_syscall_switch(scheduler_switch((uint64_t)frame));
            }
            if (fault_result == VM_FAULT_NO_MEMORY) {
                fault_signal = SIGBUS;
            }
        }
    }

    uint64_t fault_address;
    __asm__ volatile("mrs %0, far_el1" : "=r"(fault_address));
    LOG_ERROR0("Thread fault\n");
    LOG_ERROR_X("  ESR=", esr);
    LOG_ERROR_X("  EC=", (esr >> 26) & 0x3F);
    LOG_ERROR_X("  FAR=", fault_address);
    LOG_ERROR_X("  ELR=", frame->elr_el1);

    if (!current || !current->address_space) {
        panic_from_trap("missing-el0-fault-owner", frame, esr, fault_address);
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
