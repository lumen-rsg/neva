#include "../trap_internal.h"
#include "timekeeping.h"
#include "handle.h"
#include "neva_abi.h"
#include "process_image.h"
#include "service_runtime.h"
#include "signal_runtime.h"
#include "tls_context.h"

extern void* kmalloc(size_t size);
extern void kfree(void* ptr);
extern void kmalloc_track(void* ptr, NevaThread* owner);
extern void kfree_thread_owned(NevaThread* owner);

void trap_sys_fork(TrapFrame* frame) {
    NevaThread* parent = scheduler_current_thread();
    NevaThread* owner = thread_process_leader(parent);
    uint32_t fork_flags = (uint32_t)frame->x[0];
    if (!parent || !owner || !owner->address_space
        || frame->x[0] > UINT32_MAX
        || (fork_flags & ~NEVA_FORK_FLAGS_MASK) != 0) {
        frame->x[0] = (uint64_t)-1;
        return;
    }
    if (scheduler_thread_count() >= (NEVA_MAX_THREADS - 16)) {
        frame->x[0] = (uint64_t)-1;
        return;
    }

    // Allocate child thread struct + kernel stack
    NevaThread* child = (NevaThread*)kmalloc(sizeof(NevaThread));
    uint8_t* child_kstack = (uint8_t*)kmalloc(16384);
    if (!child || !child_kstack) {
        if (child) kfree(child);
        if (child_kstack) kfree(child_kstack);
        frame->x[0] = (uint64_t)-1;
        return;
    }

    // Create child address space
    AddressSpace* child_as = mmu_create_address_space();
    if (!child_as) {
        kfree(child);
        kfree(child_kstack);
        frame->x[0] = (uint64_t)-1;
        return;
    }

    // Transactionally share inheritable private pages with COW.
    if (mmu_fork_user_mapping(child_as, parent->address_space) < 0) {
        trap_destroy_address_space(child_as);
        kfree(child);
        kfree(child_kstack);
        frame->x[0] = (uint64_t)-1;
        return;
    }

    // Copy TrapFrame to child's kernel stack, child returns 0
    TrapFrame* child_frame = (TrapFrame*)(child_kstack + 16384 - sizeof(TrapFrame));
    uint8_t* dst = (uint8_t*)child_frame;
    const uint8_t* src = (const uint8_t*)frame;
    for (size_t i = 0; i < sizeof(TrapFrame); i++) dst[i] = src[i];
    child_frame->x[0] = 0;  // Child returns 0 from fork()
    child_frame->x[1] = 0;

    // The live register bank is newer than the parent's saved
    // scheduler image while the parent is executing this syscall.
    // Snapshot it at the fork point before cloning child state.
    fp_context_save(&parent->fp_state);
    child->fp_state = parent->fp_state;
    tls_context_save(&parent->tls_base);
    child->tls_base = parent->tls_base;

    // Initialize child thread struct
    object_init(&child->base, NULL);
    child->id = scheduler_alloc_pid();
    child->parent_pid = owner->id;
    child->address_space = child_as;
    child->brk_floor = owner->brk_floor;
    child->brk_base = owner->brk_base;
    child->brk_limit = owner->brk_limit;
    child->k_stack = child_kstack;
    child->kernel_sp = (uint64_t)child_frame;
    child->priority = owner->priority;
    child->state = THREAD_READY;
    child->start_time_ns = timekeeping_monotonic_ns();
    for (size_t i = 0; i < sizeof(child->comm); i++) {
        child->comm[i] = owner->comm[i];
    }

    if (process_copy_startup_info(
            child_as, owner->address_space, child->id,
            owner->capability_sandboxed) < 0) {
        trap_destroy_address_space(child_as);
        kfree(child);
        kfree(child_kstack);
        frame->x[0] = (uint64_t)-1;
        return;
    }

    // Zero IPC state
    child->ipc_peer = 0;
    child->ipc_state = IPC_NONE;
    child->ipc_transfer_handle = 0;
    child->ipc_retval = 0;
    child->ipc_buf_paddr = 0;
    child->ipc_buf_len = 0;
    child->ipc_buf_caller_va = 0;
    child->ipc_window_paddr = 0;
    child->ipc_window_len = 0;
    child->ipc_recv_async = 0;
    child->wait.reason = BLOCK_REASON_NONE;

    // Zero async IPC state
    for (int a = 0; a < IPC_ASYNC_SLOTS; a++) {
        child->async_slots[a].target_pid = 0;
    }
    child->async_count = 0;
    child->ipc_wait_slot = 0xFF;

    // Preserve exact opaque handle values across fork, including
    // generations and empty slots retained in the copied image.
    if (handle_table_init(child) < 0
        || process_handle_clone_all(child, owner) < 0) {
        process_handle_release_all(child);
        trap_destroy_address_space(child_as);
        kfree(child);
        kfree(child_kstack);
        frame->x[0] = (uint64_t)-1;
        return;
    }
    child->intrinsic_process_handle = owner->intrinsic_process_handle;

    // Initialize SHM mapping tracking (fork does not inherit SHM mappings)
    for (int i = 0; i < SHM_MAX_MAPPINGS; i++) {
        child->shm_mappings[i].handle = 0;
    }

    // A fork from a handler must also be able to return through
    // its copied signal frame. Pending signals are not inherited.
    uint64_t signal_flags = scheduler_signal_state_lock();
    child->signals = parent->signals;
    for (int sig = 0; sig < NSIG; sig++) {
        child->signals.handlers[sig] = owner->signals.handlers[sig];
        child->signals.handler_masks[sig] = owner->signals.handler_masks[sig];
    }
    child->signals.pending = 0;
    child->signals.synchronous = 0;
    scheduler_signal_state_unlock(signal_flags);

    // Inherit credentials from parent
    child->uid = owner->uid;
    child->gid = owner->gid;
    child->euid = owner->euid;
    child->egid = owner->egid;
    child->suid = owner->suid;
    child->sgid = owner->sgid;
    child->ngroups = owner->ngroups;
    child->capability_sandboxed = owner->capability_sandboxed;
    for (int gi = 0; gi < owner->ngroups && gi < 16; gi++)
        child->groups[gi] = owner->groups[gi];

    neva_handle_t child_process_handle = NEVA_INVALID_HANDLE;
    NevaStatus fork_status = service_process_prepare_fork(
        owner, child,
        (fork_flags & NEVA_FORK_START_SUSPENDED) != 0,
        &child_process_handle);
    if (fork_status != NEVA_STATUS_OK) {
        process_handle_release_all(child);
        trap_destroy_address_space(child_as);
        kfree(child);
        kfree(child_kstack);
        frame->x[0] = (uint64_t)-1;
        return;
    }

    // Track process-owned allocations for cleanup on exit
    child->owned_allocs = NULL;  // Zeroed by kmalloc, but be explicit
    kmalloc_track(child, child);
    kmalloc_track(child_kstack, child);

    // Add child to scheduler
    if (scheduler_add_thread_mode(
            child, (fork_flags & NEVA_FORK_START_SUSPENDED) != 0)
        < 0) {
        service_process_abort_fork(
            owner, child, child_process_handle);
        process_handle_release_all(child);
        trap_destroy_address_space(child_as);
        kfree_thread_owned(child);
        frame->x[0] = (uint64_t)-1;
        return;
    }

    // Return child PID to parent
    frame->x[0] = (uint64_t)child->id;
    frame->x[1] = child_process_handle;
}
