#ifndef NEVA_CORE_TRAP_INTERNAL_H
#define NEVA_CORE_TRAP_INTERNAL_H

#include "thread.h"
#include "mmu.h"
#include <stdint.h>

typedef struct TrapSyscallResult {
    int switched;
    uint64_t next_sp;
} TrapSyscallResult;

static inline TrapSyscallResult trap_syscall_continue(void) {
    return (TrapSyscallResult){ .switched = 0, .next_sp = 0 };
}

static inline TrapSyscallResult trap_syscall_switch(uint64_t next_sp) {
    return (TrapSyscallResult){ .switched = 1, .next_sp = next_sp };
}

// Entry / fault / dispatch
TrapSyscallResult trap_dispatch_syscall(TrapFrame* frame, NevaThread* current);
TrapSyscallResult trap_handle_user_fault(TrapFrame* frame, NevaThread* current,
                                         uint64_t syndrome);
uint64_t handle_el0_sync_trap(TrapFrame* frame);

// RPC
TrapSyscallResult trap_sys_rpc(TrapFrame* frame);
void trap_sys_create_ipc_console(TrapFrame* frame);

// Process lifecycle
void trap_destroy_address_space(AddressSpace* as);
TrapSyscallResult trap_sys_wait(TrapFrame* frame);
TrapSyscallResult trap_sys_wait_capability(TrapFrame* frame);
void trap_sys_fork(TrapFrame* frame);
void trap_sys_exec(TrapFrame* frame, uint64_t syscall_nr);
void trap_sys_thread_create(TrapFrame* frame);
void trap_sys_set_tid_address(TrapFrame* frame);
void trap_sys_thread_exit(TrapFrame* frame);
void trap_sys_set_tls_base(TrapFrame* frame);

// IPC
TrapSyscallResult trap_sys_ipc_call(TrapFrame* frame);
void trap_sys_ipc_async_call(TrapFrame* frame);
void trap_sys_ipc_endpoint_create(TrapFrame* frame);
TrapSyscallResult trap_sys_ipc_recv(TrapFrame* frame);
void trap_sys_ipc_poll(TrapFrame* frame);
void trap_sys_ipc_reply(TrapFrame* frame);
TrapSyscallResult trap_sys_ipc_wait(TrapFrame* frame);

// Signals
void trap_sys_signal_mask(TrapFrame* frame);
void trap_sys_signal_unwind(TrapFrame* frame);
TrapSyscallResult trap_sys_signal_suspend(TrapFrame* frame);
void trap_sys_signal_action(TrapFrame* frame, uint64_t syscall_nr);
void trap_sys_sigreturn(TrapFrame* frame);
void trap_sys_kill(TrapFrame* frame);

// Capabilities & bootstrap nameserver
void trap_sys_revoke(TrapFrame* frame);
void trap_sys_handle_close(TrapFrame* frame);
void trap_sys_handle_get_flags(TrapFrame* frame);
void trap_sys_handle_set_flags(TrapFrame* frame);
void trap_sys_handle_dup(TrapFrame* frame);
void trap_sys_ns_register(TrapFrame* frame);
void trap_sys_ns_lookup(TrapFrame* frame);

// Identity & credentials
void trap_sys_setuid(TrapFrame* frame);
void trap_sys_setgid(TrapFrame* frame);
void trap_sys_seteuid(TrapFrame* frame);
void trap_sys_setegid(TrapFrame* frame);
void trap_sys_getgroups(TrapFrame* frame);
void trap_sys_setgroups(TrapFrame* frame);
void trap_sys_credential_mint(TrapFrame* frame);
void trap_sys_credential_apply(TrapFrame* frame);
void service_process_sync_credentials(NevaThread* thread);

// Architecture IRQ classification helpers (implemented in adapters/arch/*)
int irq_controller_is_spurious(uint32_t intid);
int irq_controller_is_reschedule(uint32_t intid);

// Synchronization & byte streams
void trap_sys_byte_stream_create(TrapFrame* frame);
void trap_sys_event_create(TrapFrame* frame);
void trap_sys_event_signal(TrapFrame* frame);
TrapSyscallResult trap_sys_event_wait(TrapFrame* frame);
TrapSyscallResult trap_sys_event_wait_any(TrapFrame* frame);
TrapSyscallResult trap_sys_event_wait_any_ex(TrapFrame* frame);
void trap_sys_waitset_create(TrapFrame* frame);
void trap_sys_waitset_ctl(TrapFrame* frame);
TrapSyscallResult trap_sys_waitset_wait(TrapFrame* frame);

// VM / SHM / Pager
void trap_sys_sbrk(TrapFrame* frame);
void trap_sys_mmap(TrapFrame* frame);
void trap_sys_munmap(TrapFrame* frame);
void trap_sys_mprotect(TrapFrame* frame);
void trap_sys_madvise(TrapFrame* frame);
void trap_sys_mremap(TrapFrame* frame);
TrapSyscallResult trap_sys_msync(TrapFrame* frame);
void trap_sys_shm_create(TrapFrame* frame);
void trap_sys_shm_map(TrapFrame* frame);
void trap_sys_shm_unmap(TrapFrame* frame);
void trap_sys_vmo_create_anonymous(TrapFrame* frame);
void trap_sys_pager_create(TrapFrame* frame);
void trap_sys_vmo_create_pager(TrapFrame* frame);
void trap_sys_pager_supply(TrapFrame* frame);
void trap_sys_pager_fail(TrapFrame* frame);
void trap_sys_vmo_invalidate(TrapFrame* frame);
void trap_sys_pager_mark_clean(TrapFrame* frame);

#endif
