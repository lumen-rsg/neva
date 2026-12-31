#include "../trap_internal.h"
#include "arch_trap.h"
#include "debug.h"
#include "device_resource.h"
#include "elf.h"
#include "frame_grant.h"
#include "handle.h"
#include "ipc_buffer.h"
#include "neva_abi.h"
#include "physical_access.h"
#include "pmm.h"
#include "prng.h"
#include "process_image.h"
#include "service_runtime.h"
#include "shm.h"
#include "signal.h"
#include "signal_runtime.h"
#include "timekeeping.h"
#include "tls_context.h"
#include "user_access.h"
#include "vm_object.h"

#define SYSCALL_ARGV_MAX 3072
#define SYSCALL_ARGC_MAX 128U

extern void* kmalloc(size_t size);
extern void kfree(void* ptr);

typedef struct ExecRequest {
    NevaObject* executable;
    int file_executable;
    int vmo_executable;
    char argv_buf[SYSCALL_ARGV_MAX + 1];
    size_t argv_len;
    uint16_t argument_count;
    uintptr_t exec_info;
    size_t exec_info_length;
} ExecRequest;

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

static int exec_parse_request(NevaThread* current, const TrapFrame* frame,
                              uint64_t syscall_nr, ExecRequest* out) {
    if (frame->x[0] == 0 || frame->x[0] > UINT32_MAX) return -1;

    uint32_t executable_rights = 0;
    NevaObject* executable = process_handle_acquire(
        current, (neva_handle_t)frame->x[0],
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
        return -1;
    }

    size_t argv_len = (size_t)frame->x[2];
    uint64_t argument_count_raw = frame->x[3];
    if (argument_count_raw > SYSCALL_ARGC_MAX
        || (argument_count_raw != 0 && argv_len == 0)) {
        object_release(executable);
        return -1;
    }

    uintptr_t exec_info = (uintptr_t)frame->x[4];
    size_t exec_info_length = (size_t)frame->x[5];
    if (syscall_nr == SYS_EXEC || exec_info_length == 0) {
        exec_info = 0;
        exec_info_length = 0;
    } else if (!exec_info || exec_info_length > USER_PAGE_SIZE) {
        object_release(executable);
        return -1;
    }

    if (copy_syscall_argv(current, (uintptr_t)frame->x[1], argv_len,
                          out->argv_buf, sizeof(out->argv_buf)) < 0) {
        object_release(executable);
        return -1;
    }

    out->executable = executable;
    out->file_executable = file_executable;
    out->vmo_executable = vmo_executable;
    out->argv_len = argv_len;
    out->argument_count = (uint16_t)argument_count_raw;
    out->exec_info = exec_info;
    out->exec_info_length = exec_info_length;
    return 0;
}

// Preferred lower floor for ET_DYN PIE ASLR (leaves a 1 MiB null-guard gap
// while opening ~55 MiB of page-aligned entropy below USER_IMAGE_LIMIT).
#define EXEC_ASLR_PIE_FLOOR_PREFERRED ((uintptr_t)0x00100000ULL)
// 11-bit (32 KiB, 16-byte aligned) user stack randomization within the initial
// 64 KiB stack VMA, preserving at least 32 KiB of unprobed initial headroom.
#define EXEC_ASLR_STACK_OFFSET_MASK   0x7FF0ULL

static uintptr_t exec_choose_pie_bias(const void* header_bytes,
                                      size_t accessible_size,
                                      int* is_dyn_out) {
    *is_dyn_out = 0;
    if (!header_bytes || accessible_size < sizeof(ElfNative_Ehdr)) {
        return 0;
    }
    ElfNative_Ehdr hdr;
    __builtin_memcpy(&hdr, header_bytes, sizeof(hdr));
    if (hdr.e_ident[0] != ELFMAG0 || hdr.e_ident[1] != ELFMAG1
        || hdr.e_ident[2] != ELFMAG2 || hdr.e_ident[3] != ELFMAG3
        || hdr.e_ident[4] != ELF_NATIVE_CLASS
        || hdr.e_ident[5] != ELFDATA2LSB
        || hdr.e_type != ET_DYN) {
        return 0;
    }
    *is_dyn_out = 1;

    if (hdr.e_ehsize != sizeof(ElfNative_Ehdr)
        || hdr.e_phentsize != sizeof(ElfNative_Phdr)
        || hdr.e_phnum == 0 || hdr.e_phnum > 64U
        || hdr.e_phoff < sizeof(ElfNative_Ehdr)
        || hdr.e_phoff > accessible_size
        || (size_t)hdr.e_phnum
               > (accessible_size - (size_t)hdr.e_phoff)
                     / sizeof(ElfNative_Phdr)) {
        return 0;
    }

    const uint8_t* raw = (const uint8_t*)header_bytes;
    int have_load = 0;
    uintptr_t min_vaddr = UINTPTR_MAX;
    uintptr_t max_page_end = 0;
    for (uint16_t i = 0; i < hdr.e_phnum; i++) {
        ElfNative_Phdr ph;
        __builtin_memcpy(
            &ph, raw + (size_t)hdr.e_phoff + (size_t)i * sizeof(ph),
            sizeof(ph));
        if (ph.p_type != PT_LOAD || ph.p_memsz == 0) continue;
        uintptr_t seg_start = (uintptr_t)ph.p_vaddr;
        if (ph.p_memsz > UINTPTR_MAX - seg_start) return 0;
        uintptr_t seg_end = seg_start + (uintptr_t)ph.p_memsz;
        if (seg_end > UINTPTR_MAX - (MMU_PAGE_SIZE - 1U)) return 0;
        uintptr_t page_end = (seg_end + (MMU_PAGE_SIZE - 1U))
            & ~((uintptr_t)MMU_PAGE_SIZE - 1U);
        if (seg_start < min_vaddr) min_vaddr = seg_start;
        if (page_end > max_page_end) max_page_end = page_end;
        have_load = 1;
    }
    if (!have_load || max_page_end > USER_IMAGE_LIMIT) {
        return 0;
    }

    uintptr_t min_bias = 0;
    if (min_vaddr < USER_CODE_BASE) {
        uintptr_t delta = USER_CODE_BASE - min_vaddr;
        min_bias = (delta + (MMU_PAGE_SIZE - 1U))
            & ~((uintptr_t)MMU_PAGE_SIZE - 1U);
    }
    uintptr_t max_bias = (USER_IMAGE_LIMIT - max_page_end)
        & ~((uintptr_t)MMU_PAGE_SIZE - 1U);
    if (min_bias > max_bias) {
        return 0;
    }

    uintptr_t bias_lo = min_bias;
    if (bias_lo < EXEC_ASLR_PIE_FLOOR_PREFERRED
        && EXEC_ASLR_PIE_FLOOR_PREFERRED <= max_bias) {
        bias_lo = EXEC_ASLR_PIE_FLOOR_PREFERRED;
    }
    if (bias_lo == 0 && max_bias >= MMU_PAGE_SIZE) {
        bias_lo = MMU_PAGE_SIZE;
    }
    return (uintptr_t)prng_range_aligned(
        (uint64_t)bias_lo, (uint64_t)max_bias + (uint64_t)MMU_PAGE_SIZE,
        (uint64_t)MMU_PAGE_SIZE);
}

static AddressSpace* exec_build_address_space(NevaThread* current,
                                              const ExecRequest* req,
                                              ElfLoadResult* elf_out,
                                              int* actual_argc_out) {
    void* code_mem = NULL;
    uint32_t file_size = 0;
    if (req->file_executable && service_read_boot_image(
            req->executable, &code_mem, &file_size) != NEVA_STATUS_OK) {
        return NULL;
    }

    // Prepare the complete replacement in an unpublished address space.
    // Until this succeeds, the running image is untouched.
    AddressSpace* new_as = mmu_create_address_space();
    int load_status = -1;
    if (new_as) {
        uintptr_t dyn_bias = 0;
        int is_dyn = 0;
        if (req->vmo_executable) {
            // Pin page 0 across ELF inspection and load so non-resident page 0
            // fails closed rather than silently disabling PIE ASLR.
            VmObject* vmo = (VmObject*)req->executable;
            uintptr_t meta_phys = 0;
            uint64_t meta_gen = 0;
            if (vm_object_resident_acquire(vmo, 0, &meta_phys, &meta_gen)
                == NEVA_STATUS_OK) {
                dyn_bias = exec_choose_pie_bias(
                    physical_to_kernel(meta_phys), MMU_PAGE_SIZE, &is_dyn);
                if (!is_dyn || dyn_bias != 0) {
                    load_status = elf_load_vmo(new_as, vmo, dyn_bias, elf_out);
                }
                (void)pmm_frame_release(meta_phys);
                // Reject any concurrent VMO generation swap that turned ET_EXEC
                // into ET_DYN without randomized load bias.
                if (load_status >= 0
                    && ((!is_dyn && elf_out->load_bias != 0)
                        || (is_dyn && elf_out->load_bias != dyn_bias))) {
                    load_status = -1;
                }
            }
        } else {
            dyn_bias = exec_choose_pie_bias(code_mem, file_size, &is_dyn);
            if (!is_dyn || dyn_bias != 0) {
                load_status = elf_load(new_as, code_mem, file_size, dyn_bias,
                                       elf_out);
            }
        }
    }

    int setup_ok = new_as && load_status >= 0
        && (req->argument_count == 0
            ? process_setup_user_address_space(
                new_as, req->argv_len > 0 ? req->argv_buf : NULL,
                req->argv_len, actual_argc_out)
            : process_setup_user_address_space_vector(
                new_as, (const uint8_t*)req->argv_buf, req->argv_len,
                req->argument_count, actual_argc_out)) >= 0
        && process_copy_startup_info(
            new_as, current->address_space, current->id,
            current->capability_sandboxed) >= 0
        && (req->exec_info_length == 0
            || process_copy_exec_info(
                new_as, current->address_space, req->exec_info,
                req->exec_info_length) >= 0);

    kfree(code_mem);
    if (!setup_ok) {
        if (load_status < 0) {
            LOG_ERROR_U("EXEC: image load failed type=", req->executable->type);
        } else {
            LOG_ERROR_U("EXEC: setup failed argc=", (uint64_t)req->argument_count);
        }
        trap_destroy_address_space(new_as);
        return NULL;
    }
    return new_as;
}

static void exec_reset_signals(NevaThread* current) {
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
}

static void exec_reset_thread_state(NevaThread* current) {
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

    for (int a = 0; a < IPC_ASYNC_SLOTS; a++) {
        current->async_slots[a].target_pid = 0;
    }
    current->async_count = 0;
    current->ipc_wait_slot = 0xFF;

    // Ensure stale mapping metadata cannot survive a corrupt or concurrently
    // revoked SHM handle at the commit boundary.
    for (int i = 0; i < SHM_MAX_MAPPINGS; i++) {
        current->shm_mappings[i].handle = 0;
        current->shm_mappings[i].vaddr = 0;
        current->shm_mappings[i].page_count = 0;
    }

    // A replacement image starts with a clean architectural FP environment.
    // Clear the live bank as well as the scheduler image because this exec
    // path may return without switching.
    uint8_t* fp_state = (uint8_t*)&current->fp_state;
    for (size_t i = 0; i < sizeof(NevaFpState); i++) fp_state[i] = 0;
    fp_context_restore(&current->fp_state);
    current->tls_base = 0;
    tls_context_restore(0);
}

void trap_sys_exec(TrapFrame* frame, uint64_t syscall_nr) {
    NevaThread* current = scheduler_current_thread();
    if (!current || !current->address_space
        || current->thread_group_leader != NULL
        || current->tg_live_threads > 1U) {
        frame->x[0] = (uint64_t)-1;
        return;
    }

    ExecRequest* req = kmalloc(sizeof(*req));
    if (!req) {
        frame->x[0] = (uint64_t)-1;
        return;
    }
    if (exec_parse_request(current, frame, syscall_nr, req) < 0) {
        kfree(req);
        frame->x[0] = (uint64_t)-1;
        return;
    }

    char next_comm[16];
    thread_format_comm_from_argv(next_comm, req->argv_buf, req->argv_len, "process");

    ElfLoadResult elf_result = { 0 };
    int actual_argc = 0;
    AddressSpace* new_as = exec_build_address_space(
        current, req, &elf_result, &actual_argc);
    size_t exec_info_length = req->exec_info_length;
    object_release(req->executable);
    kfree(req);
    if (!new_as) {
        frame->x[0] = (uint64_t)-1;
        return;
    }

    service_process_exec_committed(current);
    for (size_t i = 0; i < sizeof(current->comm); i++) {
        current->comm[i] = next_comm[i];
    }

    // Point of no return. Release external mappings while the old address space
    // is still active, then switch active space before reclaiming tables.
    shm_unmap_all(current);
    frame_grant_unmap_all(current);
    device_resource_unmap_all(current);
    ipc_buffer_cleanup_thread(current);

    current->brk_floor = elf_result.brk_base;
    current->brk_base = elf_result.brk_base;
    current->brk_limit = elf_result.brk_base + (2048 * MMU_PAGE_SIZE);

    AddressSpace* old_as = process_handle_exec_commit(current, new_as);
    trap_destroy_address_space(old_as);

    exec_reset_signals(current);
    exec_reset_thread_state(current);

    uintptr_t stack_aslr_offset =
        (uintptr_t)(prng_next() & EXEC_ASLR_STACK_OFFSET_MASK);
    arch_trap_frame_init_user(
        frame, elf_result.entry_point, USER_STACK_TOP - stack_aslr_offset,
        USER_TRAMPOLINE_BASE, (uint64_t)actual_argc,
        (actual_argc > 0) ? USER_ARGV_BASE : 0,
        exec_info_length ? USER_EXEC_INFO_BASE : 0);
}
