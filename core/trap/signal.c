#include "trap_internal.h"
#include "arch_trap.h"
#include "neva_abi.h"
#include "process_authority.h"
#include "signal.h"
#include "signal_runtime.h"
#include "user_access.h"
#include "vm.h"

void trap_sys_signal_mask(TrapFrame* frame) {
    if (frame->x[0] > 3) {
        frame->x[0] = UINT64_MAX;
        return;
    }
    NevaThread* current = scheduler_current_thread();
    frame->x[0] = scheduler_signal_mask(current, (int)frame->x[0], frame->x[1]);
    frame->x[1] = current->signals.delivery_epoch;
}

void trap_sys_signal_unwind(TrapFrame* frame) {
    NevaThread* current = scheduler_current_thread();
    uint64_t flags = scheduler_signal_state_lock();
    if (current->signals.in_signal) {
        uint64_t target_sp = frame->x[0];
        uint64_t saved_sp = (uint64_t)arch_trap_frame_user_sp(
            &current->signals.saved_frame);
        int escaped_main = target_sp >= saved_sp && target_sp <= USER_STACK_TOP;
        int escaped_alt = current->signals.on_altstack
            && target_sp != 0ULL && target_sp <= USER_STACK_TOP
            && (target_sp <= current->signals.altstack_sp
                || target_sp > current->signals.altstack_sp
                                   + current->signals.altstack_size);
        if (escaped_main || escaped_alt) {
            current->signals.in_signal = 0;
            current->signals.on_altstack = 0;
            __atomic_store_n(&current->signals.blocked,
                             current->signals.saved_mask, __ATOMIC_RELEASE);
        }
    }
    frame->x[0] = 0;
    scheduler_signal_state_unlock(flags);
}

TrapSyscallResult trap_sys_signal_suspend(TrapFrame* frame) {
    if (scheduler_signal_suspend(scheduler_current_thread(), frame->x[0],
                                 frame)) {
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
    int update = syscall_nr == SYS_SIGACTION || frame->x[3] != 0;
    if ((update && (sig == SIGKILL || sig == SIGSTOP))
        || (syscall_nr == SYS_SIGNAL_ACTION && frame->x[3] > 1)) {
        frame->x[0] = (uint64_t)-1;
        return;
    }
#if UINTPTR_MAX == UINT32_MAX
    if (update && frame->x[1] > UINTPTR_MAX) {
        frame->x[0] = (uint64_t)-1;
        return;
    }
#endif
    sighandler_t new_handler = (sighandler_t)(uintptr_t)frame->x[1];
    uintptr_t handler_address = (uintptr_t)new_handler;
    if (update && new_handler != SIG_DFL && new_handler != SIG_IGN
        && (!current->address_space || (handler_address & 3U) != 0
            || !vm_address_executable(&current->address_space->vm,
                                      handler_address))) {
        frame->x[0] = (uint64_t)-1;
        return;
    }

    scheduler_signal_action(current, sig, new_handler,
        syscall_nr == SYS_SIGNAL_ACTION ? frame->x[2] : 0ULL,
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
    current->signals.on_altstack = 0;
    __atomic_store_n(&current->signals.blocked,
                     current->signals.saved_mask, __ATOMIC_RELEASE);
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
    if (!target) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_NOT_FOUND;
        return;
    }
    NevaThread* target_leader = thread_process_leader(target);
    int target_alive = __atomic_load_n(&target->state, __ATOMIC_ACQUIRE) < THREAD_DYING
        || (target == target_leader
            && __atomic_load_n(&target_leader->tg_leader_exited_early, __ATOMIC_ACQUIRE) != 0U
            && __atomic_load_n(&target_leader->tg_live_threads, __ATOMIC_ACQUIRE) > 0U
            && !__atomic_load_n(&target_leader->tg_exiting, __ATOMIC_ACQUIRE));
    if (!target_alive) {
        scheduler_thread_release(target);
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
        uint32_t kill_pid = target_leader->id;
        scheduler_thread_release(target);
        frame->x[0] = (uint64_t)scheduler_request_signal_kill(kill_pid, SIGKILL);
        return;
    }

    frame->x[0] = (uint64_t)scheduler_signal_thread(target_leader, sig);
    scheduler_thread_release(target);
}

void trap_sys_tgkill(TrapFrame* frame) {
    NevaThread* current = scheduler_current_thread();
    if (!current || frame->x[0] > UINT32_MAX
        || frame->x[1] == 0ULL || frame->x[1] > UINT32_MAX
        || frame->x[2] >= NSIG) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        return;
    }
    uint32_t tgid = (uint32_t)frame->x[0];
    if (tgid == 0U) tgid = current->tgid;
    uint32_t tid = (uint32_t)frame->x[1];
    int sig = (int)frame->x[2];

    NevaThread* target = scheduler_find_by_pid(tid);
    if (!target || target->tgid != tgid
        || __atomic_load_n(&target->state, __ATOMIC_ACQUIRE) >= THREAD_DYING) {
        if (target) scheduler_thread_release(target);
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_NOT_FOUND;
        return;
    }
    if (!process_may_signal(current, target)) {
        scheduler_thread_release(target);
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_ACCESS_DENIED;
        return;
    }
    if (sig == 0) {
        scheduler_thread_release(target);
        frame->x[0] = (uint64_t)NEVA_STATUS_OK;
        return;
    }
    if (sig == SIGKILL) {
        scheduler_thread_release(target);
        int rc = scheduler_request_signal_kill(tgid, SIGKILL);
        frame->x[0] = (uint64_t)(int64_t)(
            rc == 0 ? NEVA_STATUS_OK : NEVA_STATUS_NOT_FOUND);
        return;
    }

    int rc = scheduler_signal_specific_thread(target, sig);
    scheduler_thread_release(target);
    frame->x[0] = (uint64_t)(int64_t)(
        rc == 0 ? NEVA_STATUS_OK
        : (rc < 0 && rc >= NEVA_STATUS_LIMIT_REACHED
           ? (NevaStatus)rc : NEVA_STATUS_NOT_FOUND));
}

void trap_sys_signal_pending(TrapFrame* frame) {
    if (frame->x[0] != 0ULL) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        return;
    }
    NevaThread* current = scheduler_current_thread();
    if (!current) {
        frame->x[0] = 0ULL;
        return;
    }
    frame->x[0] = scheduler_signal_pending(current);
}

void trap_sys_signal_altstack(TrapFrame* frame) {
    NevaThread* current = scheduler_current_thread();
    if (!current || !current->address_space) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_STATE;
        return;
    }
#if UINTPTR_MAX == UINT32_MAX
    if (frame->x[0] > UINTPTR_MAX || frame->x[1] > UINTPTR_MAX) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_FAULT;
        return;
    }
#endif
    uintptr_t new_ptr = (uintptr_t)frame->x[0];
    uintptr_t old_ptr = (uintptr_t)frame->x[1];

    NevaSignalAltStackV1 next = { 0 };
    if (new_ptr != 0U) {
        if (copy_from_user(current->address_space, &next, new_ptr,
                           sizeof(next)) < 0) {
            frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_FAULT;
            return;
        }
        if (next.magic != NEVA_SIGALTSTACK_MAGIC
            || next.version != NEVA_SIGALTSTACK_VERSION
            || next.size != sizeof(next)
            || next.reserved != 0U
            || (next.flags & ~NEVA_SS_DISABLE) != 0U) {
            frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
            return;
        }
        if ((next.flags & NEVA_SS_DISABLE) == 0U) {
            if (next.size_bytes < NEVA_MINSIGSTKSZ) {
                frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
                return;
            }
            if (next.sp == 0ULL
                || next.size_bytes > USER_STACK_TOP
                || next.sp > USER_STACK_TOP - next.size_bytes) {
                frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
                return;
            }
        }
    }

    uintptr_t cur_sp = arch_trap_frame_user_sp(frame);
    uint64_t flags = scheduler_signal_state_lock();
    int on_stack = signal_is_on_altstack(&current->signals, cur_sp);
    int enabled = signal_altstack_enabled(&current->signals);
    NevaSignalAltStackV1 prev = {
        .magic = NEVA_SIGALTSTACK_MAGIC,
        .version = NEVA_SIGALTSTACK_VERSION,
        .size = (uint16_t)sizeof(prev),
        .sp = enabled ? current->signals.altstack_sp : 0ULL,
        .size_bytes = enabled ? current->signals.altstack_size : 0ULL,
        .flags = (enabled ? 0U : NEVA_SS_DISABLE)
            | (on_stack ? NEVA_SS_ONSTACK : 0U),
        .reserved = 0U,
    };
    if (new_ptr != 0U && on_stack) {
        scheduler_signal_state_unlock(flags);
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_ACCESS_DENIED;
        return;
    }
    scheduler_signal_state_unlock(flags);

    if (old_ptr != 0U
        && copy_to_user(current->address_space, old_ptr, &prev,
                        sizeof(prev)) < 0) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_FAULT;
        return;
    }

    if (new_ptr != 0U) {
        flags = scheduler_signal_state_lock();
        if (signal_is_on_altstack(&current->signals, cur_sp)) {
            scheduler_signal_state_unlock(flags);
            frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_ACCESS_DENIED;
            return;
        }
        if ((next.flags & NEVA_SS_DISABLE) != 0U) {
            current->signals.altstack_sp = 0ULL;
            current->signals.altstack_size = 0ULL;
            current->signals.altstack_flags = NEVA_SS_DISABLE;
        } else {
            current->signals.altstack_sp = next.sp;
            current->signals.altstack_size = next.size_bytes;
            current->signals.altstack_flags = 0U;
        }
        scheduler_signal_state_unlock(flags);
    }

    frame->x[0] = (uint64_t)NEVA_STATUS_OK;
}
