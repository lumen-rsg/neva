#include "../trap_internal.h"
#include "arch_cpu.h"
#include "arch_trap.h"
#include "neva_abi.h"
#include "signal_runtime.h"
#include "sys_vm.h"
#include "timekeeping.h"
#include "tls_context.h"
#include "user_access.h"

extern void* kmalloc(size_t size);
extern void kfree(void* ptr);
extern void kmalloc_track(void* ptr, NevaThread* owner);
extern void kfree_thread_owned(NevaThread* owner);

void trap_sys_thread_create(TrapFrame* frame) {
    NevaThread* current = scheduler_current_thread();
    NevaThread* leader = thread_process_leader(current);
    if (!current || !leader || !leader->address_space || leader->tg_exiting) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_STATE;
        return;
    }
    if (scheduler_thread_count() >= (NEVA_MAX_THREADS - 16)
        || leader->tg_live_threads >= 64U) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_LIMIT_REACHED;
        return;
    }

    NevaThreadCreateV1 req = { 0 };
    if (copy_from_user(leader->address_space, &req, (uintptr_t)frame->x[0],
                       sizeof(req)) < 0) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_FAULT;
        return;
    }
    if (req.magic != NEVA_THREAD_CREATE_MAGIC
        || req.version != NEVA_THREAD_CREATE_VERSION
        || req.size != sizeof(req)
        || req.flags != 0
        || req.entry == 0 || req.entry >= USER_STACK_TOP
        || req.stack == 0 || (req.stack & 0xFULL) != 0
        || req.stack > USER_STACK_TOP) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        return;
    }

    if (req.parent_tid_va != 0
        && !user_range_accessible(leader->address_space,
                                  (uintptr_t)req.parent_tid_va,
                                  sizeof(uint32_t), 1)) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_FAULT;
        return;
    }

    NevaThread* sibling = (NevaThread*)kmalloc(sizeof(NevaThread));
    uint8_t* kstack = (uint8_t*)kmalloc(16384);
    if (!sibling || !kstack) {
        if (sibling) kfree(sibling);
        if (kstack) kfree(kstack);
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
        return;
    }

    object_init(&sibling->base, NULL);
    sibling->tgid = leader->id;
    sibling->thread_group_leader = leader;
    sibling->address_space = leader->address_space;
    sibling->handles = NULL;
    sibling->parent_pid = 0;
    sibling->k_stack = kstack;
    sibling->priority = leader->priority;
    sibling->tls_base = req.tls_base;
    sibling->clear_tid_va = (uintptr_t)req.clear_tid_va;
    sibling->ipc_wait_slot = 0xFF;
    sibling->start_time_ns = timekeeping_monotonic_ns();
    for (size_t i = 0; i < sizeof(sibling->comm); i++) {
        sibling->comm[i] = leader->comm[i];
    }
    sibling->service_domain = leader->service_domain;

    uint64_t sig_flags = scheduler_signal_state_lock();
    sibling->signals.blocked = current->signals.blocked;
    scheduler_signal_state_unlock(sig_flags);

    fp_context_save(&current->fp_state);
    sibling->fp_state = current->fp_state;

    TrapFrame* child_frame = (TrapFrame*)(kstack + 16384 - sizeof(TrapFrame));
    arch_trap_frame_init_user(child_frame, (uintptr_t)req.entry,
                              (uintptr_t)req.stack, 0, req.arg, 0, 0);
    sibling->kernel_sp = (uint64_t)child_frame;

    kmalloc_track(sibling, sibling);
    kmalloc_track(kstack, sibling);

    // Pre-reap any pending zombie outside leader->cred_lock so cred_lock
    // never wraps release_thread_resources() with IRQs disabled.
    scheduler_reap_if_near_limit();

    // Serialize credential snapshot + thread-group publication against
    // concurrent set*id/setgroups/credential_apply so a newly published
    // sibling can never retain stale pre-drop credentials.
    uint32_t tid = 0;
    NevaStatus add_status = NEVA_STATUS_OK;
    uint64_t cred_irq = thread_cred_lock(leader);
    if (leader->tg_exiting) {
        add_status = NEVA_STATUS_BAD_STATE;
    } else if (__atomic_load_n(&leader->tg_live_threads, __ATOMIC_ACQUIRE)
               >= 64U) {
        add_status = NEVA_STATUS_LIMIT_REACHED;
    } else {
        thread_cred_copy_locked(sibling, leader);
        sibling->capability_sandboxed = leader->capability_sandboxed;
        tid = scheduler_alloc_pid();
        sibling->id = tid;
        if (scheduler_add_group_thread_no_reap(leader, sibling) < 0) {
            add_status = NEVA_STATUS_LIMIT_REACHED;
        }
    }
    thread_cred_unlock(leader, cred_irq);

    if (add_status != NEVA_STATUS_OK) {
        kfree_thread_owned(sibling);
        frame->x[0] = (uint64_t)(int64_t)add_status;
        return;
    }

    // Write *parent_tid_va only after publication succeeds so LIMIT_REACHED
    // never dirties user memory with an uncommitted TID.
    if (req.parent_tid_va != 0) {
        (void)copy_to_user(leader->address_space, (uintptr_t)req.parent_tid_va,
                           &tid, sizeof(tid));
    }

    arch_cpu_send_event();
    frame->x[0] = tid;
}

void trap_sys_set_tid_address(TrapFrame* frame) {
    NevaThread* current = scheduler_current_thread();
    if (!current) {
        frame->x[0] = 0;
        return;
    }
    current->clear_tid_va = (uintptr_t)frame->x[0];
    frame->x[0] = current->id;
}

void trap_sys_thread_exit(TrapFrame* frame) {
    NevaThread* current = scheduler_current_thread();
    int exit_code = (int)frame->x[0];
    uintptr_t unmap_base = (uintptr_t)frame->x[1];
    size_t unmap_size = (size_t)frame->x[2];

    if (unmap_size > 0 && unmap_base != 0) {
        (void)sys_vm_munmap(current, unmap_base, unmap_size);
    }
    if (current && current->address_space && current->clear_tid_va != 0) {
        scheduler_futex_clear_and_wake(current, current->clear_tid_va);
    }
    scheduler_exit_current_thread(exit_code);
}

void trap_sys_set_tls_base(TrapFrame* frame) {
    NevaThread* current = scheduler_current_thread();
    if (!current) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_STATE;
        return;
    }
    current->tls_base = frame->x[0];
    tls_context_restore(current->tls_base);
    frame->x[0] = (uint64_t)NEVA_STATUS_OK;
}
