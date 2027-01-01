#include "trap_internal.h"
#include "neva_abi.h"
#include "service_runtime.h"
#include "signal_runtime.h"

// Outlined so its address-taken `blocked` local does not force a stack canary
// onto trap_dispatch_syscall() for every unrelated syscall.
[[gnu::noinline]] static TrapSyscallResult trap_sys_futex(TrapFrame* frame,
                                                          NevaThread* current) {
    uintptr_t uaddr = (uintptr_t)frame->x[0];
    if (frame->x[1] > UINT32_MAX) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED;
        return trap_syscall_continue();
    }
    uint32_t op = (uint32_t)frame->x[1];
    if ((op & ~NEVA_FUTEX_FLAGS_MASK) != 0U) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED;
        return trap_syscall_continue();
    }
    uint32_t cmd = op & NEVA_FUTEX_CMD_MASK;
    uint32_t val = (uint32_t)frame->x[2];
    if (cmd == NEVA_FUTEX_WAIT) {
        int blocked = 0;
        NevaStatus st = scheduler_futex_wait(
            current, uaddr, op, val, frame->x[3], frame, &blocked);
        if (blocked) return trap_syscall_switch(scheduler_switch((uint64_t)frame));
        frame->x[0] = (uint64_t)(int64_t)st;
    } else if (cmd == NEVA_FUTEX_WAKE) {
        frame->x[0] = (uint64_t)scheduler_futex_wake(current, uaddr, op, val);
    } else if (cmd == NEVA_FUTEX_REQUEUE) {
        frame->x[0] = (uint64_t)scheduler_futex_requeue(
            current, uaddr, op, val, (uint32_t)frame->x[3],
            (uintptr_t)frame->x[4]);
    } else if (cmd == NEVA_FUTEX_CMP_REQUEUE) {
        frame->x[0] = (uint64_t)scheduler_futex_cmp_requeue(
            current, uaddr, op, val, (uint32_t)frame->x[3],
            (uintptr_t)frame->x[4], (uint32_t)frame->x[5]);
    } else {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED;
    }
    return trap_syscall_continue();
}

TrapSyscallResult trap_dispatch_syscall(TrapFrame* frame, NevaThread* current) {
    uint64_t syscall_nr = frame->x[8];

    switch (syscall_nr) {
    case SYS_RPC:
        return trap_sys_rpc(frame);

    case SYS_YIELD:
        return trap_syscall_switch(scheduler_switch((uint64_t)frame));

    case SYS_SPAWN:
    case SYS_SPAWN_WITH_CONSOLE:
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED;
        break;

    case SYS_EXIT:
        scheduler_kill_current((int)frame->x[0]);
        break;

    case SYS_GETPID:
        frame->x[0] = current ? current->tgid : 0;
        break;

    case SYS_GETTID:
        frame->x[0] = current ? current->id : 0;
        break;

    case SYS_THREAD_CREATE:
        trap_sys_thread_create(frame);
        break;

    case SYS_SET_TID_ADDRESS:
        trap_sys_set_tid_address(frame);
        break;

    case SYS_THREAD_EXIT:
        trap_sys_thread_exit(frame);
        break;

    case SYS_SET_TLS_BASE:
        trap_sys_set_tls_base(frame);
        break;

    case SYS_FUTEX:
        return trap_sys_futex(frame, current);

    case SYS_WAIT:
        return trap_sys_wait(frame);

    case SYS_WAIT_CAPABILITY:
        return trap_sys_wait_capability(frame);

    case SYS_SBRK:
        trap_sys_sbrk(frame);
        break;

    case SYS_MMAP:
        trap_sys_mmap(frame);
        break;

    case SYS_MUNMAP:
        trap_sys_munmap(frame);
        break;

    case SYS_MPROTECT:
        trap_sys_mprotect(frame);
        break;

    case SYS_MADVISE:
        trap_sys_madvise(frame);
        break;

    case SYS_MREMAP:
        trap_sys_mremap(frame);
        break;

    case SYS_IPC_CALL:
        return trap_sys_ipc_call(frame);

    case SYS_IPC_RECV:
        return trap_sys_ipc_recv(frame);

    case SYS_IPC_REPLY:
        trap_sys_ipc_reply(frame);
        break;

    case SYS_NS_REGISTER:
        trap_sys_ns_register(frame);
        break;

    case SYS_NS_LOOKUP:
        trap_sys_ns_lookup(frame);
        break;

    case SYS_SLEEP: {
        uint64_t ms = frame->x[0];
        if (ms == 0) return trap_syscall_switch(scheduler_switch((uint64_t)frame));
        current->ipc_state = IPC_NONE;
        scheduler_sleep_current(current, ms);
        return trap_syscall_switch(scheduler_switch((uint64_t)frame));
    }

    case SYS_SIGNAL_MASK:
        trap_sys_signal_mask(frame);
        break;

    case SYS_SIGNAL_UNWIND:
        trap_sys_signal_unwind(frame);
        break;

    case SYS_SIGNAL_SUSPEND:
        return trap_sys_signal_suspend(frame);

    case SYS_SIGNAL_ACTION:
    case SYS_SIGACTION:
        trap_sys_signal_action(frame, syscall_nr);
        break;

    case SYS_SIGRETURN:
        trap_sys_sigreturn(frame);
        break;

    case SYS_KILL:
        trap_sys_kill(frame);
        break;

    case SYS_TGKILL:
        trap_sys_tgkill(frame);
        break;

    case SYS_SIGNAL_PENDING:
        trap_sys_signal_pending(frame);
        break;

    case SYS_SIGNAL_ALTSTACK:
        trap_sys_signal_altstack(frame);
        break;

    case SYS_FORK:
        trap_sys_fork(frame);
        break;

    case SYS_EXEC:
    case SYS_EXEC_IMAGE:
        trap_sys_exec(frame, syscall_nr);
        break;

    case SYS_IPC_ASYNC_CALL:
        trap_sys_ipc_async_call(frame);
        break;

    case SYS_IPC_WAIT:
        return trap_sys_ipc_wait(frame);

    case SYS_REVOKE:
        trap_sys_revoke(frame);
        break;

    case SYS_IPC_POLL:
        trap_sys_ipc_poll(frame);
        break;

    case SYS_GETUID:
        frame->x[0] = (uint64_t)thread_cred_snapshot(current).uid;
        break;

    case SYS_GETGID:
        frame->x[0] = (uint64_t)thread_cred_snapshot(current).gid;
        break;

    case SYS_SETUID:
        trap_sys_setuid(frame);
        break;

    case SYS_SETGID:
        trap_sys_setgid(frame);
        break;

    case SYS_GETEUID:
        frame->x[0] = (uint64_t)thread_cred_snapshot(current).euid;
        break;

    case SYS_GETEGID:
        frame->x[0] = (uint64_t)thread_cred_snapshot(current).egid;
        break;

    case SYS_SETEUID:
        trap_sys_seteuid(frame);
        break;

    case SYS_SETEGID:
        trap_sys_setegid(frame);
        break;

    case SYS_GETGROUPS:
        trap_sys_getgroups(frame);
        break;

    case SYS_SETGROUPS:
        trap_sys_setgroups(frame);
        break;

    case SYS_SHM_CREATE:
        trap_sys_shm_create(frame);
        break;

    case SYS_SHM_MAP:
        trap_sys_shm_map(frame);
        break;

    case SYS_SHM_UNMAP:
        trap_sys_shm_unmap(frame);
        break;

    case SYS_CREATE_IPC_CONSOLE:
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED;
        break;

    case SYS_HANDLE_CLOSE:
        trap_sys_handle_close(frame);
        break;

    case SYS_HANDLE_GET_FLAGS:
        trap_sys_handle_get_flags(frame);
        break;

    case SYS_HANDLE_SET_FLAGS:
        trap_sys_handle_set_flags(frame);
        break;

    case SYS_HANDLE_DUP:
        trap_sys_handle_dup(frame);
        break;

    case SYS_IPC_ENDPOINT_CREATE:
        trap_sys_ipc_endpoint_create(frame);
        break;

    case SYS_CREDENTIAL_MINT:
        trap_sys_credential_mint(frame);
        break;

    case SYS_CREDENTIAL_APPLY:
        trap_sys_credential_apply(frame);
        break;

    case SYS_BYTE_STREAM_CREATE:
        trap_sys_byte_stream_create(frame);
        break;

    case SYS_EVENT_CREATE:
        trap_sys_event_create(frame);
        break;

    case SYS_EVENT_SIGNAL:
        trap_sys_event_signal(frame);
        break;

    case SYS_EVENT_WAIT:
        return trap_sys_event_wait(frame);

    case SYS_EVENT_WAIT_ANY:
        return trap_sys_event_wait_any(frame);

    case SYS_EVENT_WAIT_ANY_EX:
        return trap_sys_event_wait_any_ex(frame);

    case SYS_WAITSET_CREATE:
        trap_sys_waitset_create(frame);
        break;

    case SYS_WAITSET_CTL:
        trap_sys_waitset_ctl(frame);
        break;

    case SYS_WAITSET_WAIT:
        return trap_sys_waitset_wait(frame);

    case SYS_VMO_CREATE_ANONYMOUS:
        trap_sys_vmo_create_anonymous(frame);
        break;

    case SYS_PAGER_CREATE:
        trap_sys_pager_create(frame);
        break;

    case SYS_VMO_CREATE_PAGER:
        trap_sys_vmo_create_pager(frame);
        break;

    case SYS_PAGER_SUPPLY:
        trap_sys_pager_supply(frame);
        break;

    case SYS_PAGER_FAIL:
        trap_sys_pager_fail(frame);
        break;

    case SYS_VMO_INVALIDATE:
        trap_sys_vmo_invalidate(frame);
        break;

    case SYS_MSYNC:
        return trap_sys_msync(frame);

    case SYS_PAGER_MARK_CLEAN:
        trap_sys_pager_mark_clean(frame);
        break;

    case SYS_SERVICE_CALL:
        if (service_syscall_call(frame, current, 0, 0)) {
            return trap_syscall_switch(scheduler_switch((uint64_t)frame));
        }
        break;

    case SYS_SERVICE_ASYNC_CALL:
        (void)service_syscall_call(frame, current, 1, 0);
        break;

    case SYS_SERVICE_CALL_PAIR:
        if (service_syscall_call(frame, current, 0, 1)) {
            return trap_syscall_switch(scheduler_switch((uint64_t)frame));
        }
        break;

    case SYS_SERVICE_ASYNC_PAIR:
        (void)service_syscall_call(frame, current, 1, 1);
        break;

    case SYS_SERVICE_RECV:
        if (service_syscall_recv(frame, current)) {
            return trap_syscall_switch(scheduler_switch((uint64_t)frame));
        }
        break;

    case SYS_SERVICE_REPLY:
        (void)service_syscall_reply(frame, current);
        break;

    case SYS_SERVICE_WAIT:
        if (service_syscall_wait(frame, current)) {
            return trap_syscall_switch(scheduler_switch((uint64_t)frame));
        }
        break;

    default:
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED;
        break;
    }

    return trap_syscall_continue();
}
