#include "trap_internal.h"
#include "arch_trap.h"
#include "neva_abi.h"
#include "process_authority.h"
#include "signal.h"
#include "signal_runtime.h"
#include "vm.h"

void trap_sys_signal_mask(TrapFrame* frame) {
    if (frame->x[0] > 3 || frame->x[1] > UINT32_MAX) {
        frame->x[0] = UINT64_MAX;
        return;
    }
    NevaThread* current = scheduler_current_thread();
    frame->x[0] = scheduler_signal_mask(current,
        (int)frame->x[0], (uint32_t)frame->x[1]);
    frame->x[1] = current->signals.delivery_epoch;
}

void trap_sys_signal_unwind(TrapFrame* frame) {
    NevaThread* current = scheduler_current_thread();
    uint64_t flags = scheduler_signal_state_lock();
    if (current->signals.in_signal
        && frame->x[0] >= arch_trap_frame_user_sp(&current->signals.saved_frame)
        && frame->x[0] <= USER_STACK_TOP) {
        current->signals.in_signal = 0;
        current->signals.blocked = current->signals.saved_mask;
    }
    frame->x[0] = 0;
    scheduler_signal_state_unlock(flags);
}

TrapSyscallResult trap_sys_signal_suspend(TrapFrame* frame) {
    if (frame->x[0] > UINT32_MAX) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        return trap_syscall_continue();
    }
    if (scheduler_signal_suspend(scheduler_current_thread(),
            (uint32_t)frame->x[0], frame)) {
        return trap_syscall_switch(scheduler_switch((uint64_t)frame));
    }
    return trap_syscall_continue();
}

void trap_sys_signal_action(TrapFrame* frame, uint64_t syscall_nr) {
    NevaThread* current = scheduler_current_thread();
    if (frame->x[0] == 0 || frame->x[0] >= NSIG) {
        frame->x[0] = (uint64_t)-1;
        return;
    }
    int sig = (int)frame->x[0];
    sighandler_t new_handler = (sighandler_t)frame->x[1];
    int update = syscall_nr == SYS_SIGACTION || frame->x[3] != 0;
    if ((update && (sig == SIGKILL || sig == SIGSTOP))
        || (syscall_nr == SYS_SIGNAL_ACTION
            && (frame->x[2] > UINT32_MAX || frame->x[3] > 1))) {
        frame->x[0] = (uint64_t)-1;
        return;
    }
    uintptr_t handler_address = (uintptr_t)new_handler;
    if (update && new_handler != SIG_DFL && new_handler != SIG_IGN
        && (!current->address_space || (handler_address & 3U) != 0
            || !vm_address_executable(&current->address_space->vm,
                                      handler_address))) {
        frame->x[0] = (uint64_t)-1;
        return;
    }

    scheduler_signal_action(current, sig, new_handler,
        syscall_nr == SYS_SIGNAL_ACTION ? (uint32_t)frame->x[2] : 0,
        update, frame);
}

void trap_sys_sigreturn(TrapFrame* frame) {
    NevaThread* current = scheduler_current_thread();
    uint64_t signal_flags = scheduler_signal_state_lock();
    if (!current->signals.in_signal) {
        frame->x[0] = (uint64_t)-1;
        scheduler_signal_state_unlock(signal_flags);
        return;
    }
    // Restore saved frame (word-sized struct copy instead of byte loop).
    *frame = current->signals.saved_frame;
    current->fp_state = current->signals.saved_fp_state;
    current->signals.in_signal = 0;
    current->signals.blocked = current->signals.saved_mask;
    scheduler_signal_state_unlock(signal_flags);
    // Safe outside g_sched_lock: syscall_depth > 0 prevents preemption of
    // current until trap_dispatch_syscall returns.
    fp_context_restore(&current->fp_state);
}

void trap_sys_kill(TrapFrame* frame) {
    NevaThread* current = scheduler_current_thread();
    uint32_t target_pid = (uint32_t)frame->x[0];
    int sig = (int)frame->x[1];

    if (frame->x[0] > UINT32_MAX || !target_pid || frame->x[1] >= NSIG) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        return;
    }

    NevaThread* target = scheduler_find_by_pid(target_pid);
    if (!target || target->state >= THREAD_DYING) {
        if (target) scheduler_thread_release(target);
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_NOT_FOUND;
        return;
    }

    // Match the POSIX ownership boundary: root may signal any process;
    // otherwise the effective sender UID must match a real, effective,
    // or saved target UID. Self-signals are always authorized.
    if (!process_may_signal(current, target)) {
        scheduler_thread_release(target);
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_ACCESS_DENIED;
        return;
    }
    if (sig == 0) {
        scheduler_thread_release(target);
        frame->x[0] = NEVA_STATUS_OK;
        return;
    }

    // SIGKILL cannot be caught. A running target transitions through
    // DYING on its owning CPU after a reschedule IPI.
    if (sig == SIGKILL) {
        scheduler_thread_release(target);
        frame->x[0] = (uint64_t)scheduler_request_signal_kill(target_pid, SIGKILL);
        return;
    }

    frame->x[0] = (uint64_t)scheduler_signal_thread(target, sig);
    scheduler_thread_release(target);
}
