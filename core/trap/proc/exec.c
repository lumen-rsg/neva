#include "../trap_internal.h"
#include "debug.h"
#include "device_resource.h"
#include "elf.h"
#include "frame_grant.h"
#include "handle.h"
#include "ipc_buffer.h"
#include "neva_abi.h"
#include "process_image.h"
#include "service_runtime.h"
#include "shm.h"
#include "signal.h"
#include "signal_runtime.h"
#include "user_access.h"
#include "vm_object.h"

#define SYSCALL_ARGV_MAX 128

extern void kfree(void* ptr);

static int copy_syscall_argv(NevaThread* current, uintptr_t user_argv,
                             size_t user_argv_len, char* kernel_argv,
                             size_t kernel_argv_size) {
    if (!kernel_argv || kernel_argv_size == 0) return -1;
    kernel_argv[0] = '\0';

    if (user_argv_len == 0) return 0;
    if (!current || !current->address_space || user_argv == 0
        || user_argv_len >= kernel_argv_size) {
        return -1;
    }
    if (copy_from_user(current->address_space, kernel_argv, user_argv,
                       user_argv_len) < 0) {
        return -1;
    }
    kernel_argv[user_argv_len] = '\0';
    return 0;
}

void trap_sys_exec(TrapFrame* frame, uint64_t syscall_nr) {
    NevaThread* current = scheduler_current_thread();
    if (!current || !current->address_space) {
        frame->x[0] = (uint64_t)-1;
        return;
    }

    // Pin the caller-selected executable capability and copy all
    // user input before preparing replacement mappings. EL1 never
    // performs pathname lookup on this path.
    if (frame->x[0] == 0 || frame->x[0] > UINT32_MAX) {
        frame->x[0] = (uint64_t)-1;
        return;
    }
    neva_handle_t executable_handle = (neva_handle_t)frame->x[0];
    uint32_t executable_rights = 0;
    NevaObject* executable = process_handle_acquire(
        current, executable_handle,
        HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC,
        &executable_rights);
    int file_executable = executable
        && executable->type == NEVA_OBJECT_FILE
        && (executable_rights
            & (HANDLE_RIGHT_EXECUTE | HANDLE_RIGHT_EXECUTE_MAP))
            == (HANDLE_RIGHT_EXECUTE | HANDLE_RIGHT_EXECUTE_MAP);
    int vmo_executable = executable
        && executable->type == NEVA_OBJECT_VM_OBJECT
        && (executable_rights & HANDLE_RIGHT_EXECUTE_MAP) != 0;
    if (!file_executable && !vmo_executable) {
        object_release(executable);
        frame->x[0] = (uint64_t)-1;
        return;
    }
    size_t argv_len = (size_t)frame->x[2];
    uint64_t argument_count_raw = frame->x[3];
    if (argument_count_raw > 16U
        || (argument_count_raw != 0 && argv_len == 0)) {
        object_release(executable);
        frame->x[0] = (uint64_t)-1;
        return;
    }
    uint16_t argument_count = (uint16_t)argument_count_raw;
    uintptr_t exec_info = (uintptr_t)frame->x[4];
    size_t exec_info_length = (size_t)frame->x[5];
    if (syscall_nr == SYS_EXEC
        || exec_info_length == 0) {
        exec_info = 0;
        exec_info_length = 0;
    } else if (!exec_info || exec_info_length > USER_PAGE_SIZE) {
        object_release(executable);
        frame->x[0] = (uint64_t)-1;
        return;
    }
    char argv_buf[SYSCALL_ARGV_MAX];
    if (copy_syscall_argv(current, (uintptr_t)frame->x[1], argv_len,
                             argv_buf, sizeof(argv_buf)) < 0) {
        object_release(executable);
        frame->x[0] = (uint64_t)-1;
        return;
    }

    void* code_mem = NULL;
    uint32_t file_size = 0;
    if (file_executable && service_read_boot_image(
            executable, &code_mem, &file_size) != NEVA_STATUS_OK) {
        object_release(executable);
        frame->x[0] = (uint64_t)-1;
        return;
    }

    // Prepare the complete replacement in an unpublished address
    // space. Until this succeeds, the running image is untouched.
    AddressSpace* new_as = mmu_create_address_space();
    ElfLoadResult elf_result;
    int actual_argc = 0;
    int load_status = -1;
    if (new_as) {
        load_status = vmo_executable
            ? elf_load_vmo(new_as, (VmObject*)executable, 0,
                           &elf_result)
            : elf_load(new_as, code_mem, file_size, 0,
                       &elf_result);
    }
    if (!new_as
        || load_status < 0
        || (argument_count == 0
            ? process_setup_user_address_space(
                new_as, argv_len > 0 ? argv_buf : NULL,
                argv_len, &actual_argc)
            : process_setup_user_address_space_vector(
                new_as, (const uint8_t*)argv_buf, argv_len,
                argument_count, &actual_argc)) < 0
        || process_copy_startup_info(
            new_as, current->address_space, current->id,
            current->capability_sandboxed) < 0
        || (exec_info_length != 0
            && process_copy_exec_info(
                new_as, current->address_space, exec_info,
                exec_info_length) < 0)) {
        if (load_status < 0) {
            LOG_ERROR_U("EXEC: image load failed type=", executable->type);
        }
        kfree(code_mem);
        object_release(executable);
        trap_destroy_address_space(new_as);
        frame->x[0] = (uint64_t)-1;
        return;
    }
    kfree(code_mem);
    object_release(executable);

    service_process_exec_committed(current);

    // Point of no return. Release external mappings while the old
    // address space is still active, then switch TTBR0 before
    // reclaiming any of its page-table pages.
    shm_unmap_all(current);
    frame_grant_unmap_all(current);
    device_resource_unmap_all(current);
    ipc_buffer_cleanup_thread(current);

    current->brk_floor = elf_result.brk_base;
    current->brk_base = elf_result.brk_base;
    current->brk_limit = elf_result.brk_base + (2048 * MMU_PAGE_SIZE);

    // All fallible image preparation is complete. Detach the
    // process-local CLOEXEC set and publish the new address space
    // at one commit point. TTBR0 changes with local IRQs masked;
    // final destructors run afterward without the capability lock.
    AddressSpace* old_as = process_handle_exec_commit(current, new_as);
    trap_destroy_address_space(old_as);

    // Exec preserves ignored dispositions, pending signals, and the mask.
    uint64_t signal_flags = scheduler_signal_state_lock();
    uint32_t inherited_mask = current->signals.blocked;
    uint32_t inherited_pending = current->signals.pending;
    uint32_t ignored = 0;
    for (int signal_number = 1; signal_number < NSIG; signal_number++) {
        if (current->signals.handlers[signal_number] == SIG_IGN) {
            ignored |= 1U << signal_number;
        }
    }
    uint8_t* sig = (uint8_t*)&current->signals;
    for (size_t i = 0; i < sizeof(SignalState); i++) sig[i] = 0;
    current->signals.blocked = inherited_mask;
    current->signals.pending = inherited_pending;
    for (int signal_number = 1; signal_number < NSIG; signal_number++) {
        if (ignored & (1U << signal_number)) {
            current->signals.handlers[signal_number] = SIG_IGN;
        }
    }
    scheduler_signal_state_unlock(signal_flags);

    // Reset IPC state
    current->ipc_peer = 0;
    current->ipc_state = IPC_NONE;
    current->ipc_transfer_handle = 0;
    current->ipc_retval = 0;
    current->ipc_buf_paddr = 0;
    current->ipc_buf_len = 0;
    current->ipc_buf_caller_va = 0;
    current->ipc_window_paddr = 0;
    current->ipc_window_len = 0;
    current->ipc_recv_async = 0;
    current->wait.reason = BLOCK_REASON_NONE;

    // Reset async IPC state
    for (int a = 0; a < IPC_ASYNC_SLOTS; a++) {
        current->async_slots[a].target_pid = 0;
    }
    current->async_count = 0;
    current->ipc_wait_slot = 0xFF;

    // Ensure stale mapping metadata cannot survive a corrupt or
    // concurrently revoked SHM handle at the commit boundary.
    for (int i = 0; i < SHM_MAX_MAPPINGS; i++) {
        current->shm_mappings[i].handle = 0;
        current->shm_mappings[i].vaddr = 0;
        current->shm_mappings[i].page_count = 0;
    }

    // A replacement image starts with a clean architectural FP
    // environment. Clear the live bank as well as the scheduler
    // image because this exec path may return without switching.
    uint8_t* fp_state = (uint8_t*)&current->fp_state;
    for (size_t i = 0; i < sizeof(NevaFpState); i++) fp_state[i] = 0;
    fp_context_restore(&current->fp_state);

    // Forge new TrapFrame on current kernel stack
    uint8_t* fp = (uint8_t*)frame;
    for (size_t i = 0; i < sizeof(TrapFrame); i++) fp[i] = 0;
    frame->elr_el1 = elf_result.entry_point;
    frame->sp_el0 = USER_STACK_TOP;
    frame->spsr_el1 = 0x340;  // EL0t, IRQ unmasked
    frame->lr = USER_TRAMPOLINE_BASE;
    frame->x[0] = (uint64_t)actual_argc;
    frame->x[1] = (actual_argc > 0) ? USER_ARGV_BASE : 0;
    frame->x[2] = exec_info_length ? USER_EXEC_INFO_BASE : 0;
}
