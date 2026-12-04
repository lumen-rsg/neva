#include "../trap_internal.h"
#include "debug.h"
#include "handle.h"
#include "neva_abi.h"
#include "service_runtime.h"

extern void kfree(void* ptr);

void trap_destroy_address_space(AddressSpace* as) {
    if (!as) return;
    if (mmu_destroy_address_space(as) == NEVA_STATUS_OK) {
        kfree(as);
    } else {
        LOG_ERROR0("VM: address space destruction deferred by a live pin\n");
    }
}

TrapSyscallResult trap_sys_wait(TrapFrame* frame) {
    NevaThread* current = scheduler_current_thread();
    uint64_t selector_value = frame->x[0];
    uint64_t options_value = frame->x[1];
    uint32_t options = (uint32_t)options_value;
    uint64_t deadline_ns = frame->x[2];
    uint32_t report_bits = options & (WAIT_REPORT_EXITED
                                       | WAIT_REPORT_STOPPED
                                       | WAIT_REPORT_CONTINUED);
    if (selector_value > UINT32_MAX || options_value > UINT32_MAX
        || report_bits == 0
        || (options & ~WAIT_OPTIONS_MASK) != 0) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        return trap_syscall_continue();
    }
    int blocked = 0;
    NevaStatus status = scheduler_wait_child(
        current, (uint32_t)selector_value, options, deadline_ns,
        frame, &blocked);
    if (blocked) return trap_syscall_switch(scheduler_switch((uint64_t)frame));
    frame->x[0] = (uint64_t)(int64_t)status;
    return trap_syscall_continue();
}

TrapSyscallResult trap_sys_wait_capability(TrapFrame* frame) {
    uint64_t selector_value = frame->x[0];
    uint64_t options_value = frame->x[1];
    uint32_t options = (uint32_t)options_value;
    uint32_t report_bits = options & (WAIT_REPORT_EXITED
                                       | WAIT_REPORT_STOPPED
                                       | WAIT_REPORT_CONTINUED);
    if (selector_value == 0 || selector_value > UINT32_MAX
        || options_value > UINT32_MAX || report_bits == 0
        || (options & ~WAIT_OPTIONS_MASK) != 0) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        return trap_syscall_continue();
    }
    NevaThread* current = scheduler_current_thread();
    NevaObject* selector = process_handle_acquire(
        current, (uint32_t)selector_value, HANDLE_RIGHT_INSPECT, NULL);
    if (!selector) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
        return trap_syscall_continue();
    }
    uint32_t selector_type = 0;
    uint64_t selector_id = 0;
    uint32_t selector_generation = 0;
    NevaStatus status = service_wait_selector_identity(
        selector, &selector_type, &selector_id, &selector_generation);
    object_release(selector);
    if (status != NEVA_STATUS_OK) {
        frame->x[0] = (uint64_t)(int64_t)status;
        return trap_syscall_continue();
    }
    int blocked = 0;
    status = scheduler_wait_child_capability(
        current, selector_type, selector_id, selector_generation,
        options, frame->x[2], frame, &blocked);
    if (blocked) return trap_syscall_switch(scheduler_switch((uint64_t)frame));
    frame->x[0] = (uint64_t)(int64_t)status;
    return trap_syscall_continue();
}
