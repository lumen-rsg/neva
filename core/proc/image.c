#include "process_image.h"
#include "arch_trap.h"
#include "debug.h"
#include "kernel_address.h"
#include "physical_access.h"
#include "pmm.h"
#include "prng.h"
#include "service.h"
#include "user_access.h"
#include <stddef.h>
#include <stdint.h>

static struct {
    _Alignas(64) SpinLock lock;
    uintptr_t exit_trampoline_phys;
    uintptr_t sig_trampoline_phys;
} g_shared_trampolines = { 0 };

static void zero_page_words(void* page) {
    uint64_t* words = (uint64_t*)page;
    for (size_t i = 0; i < USER_PAGE_SIZE / sizeof(uint64_t); i++) {
        words[i] = 0;
    }
}

static uintptr_t acquire_shared_trampoline(uintptr_t* slot,
                                           const uint8_t* code,
                                           size_t code_len) {
    uintptr_t phys = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
    if (phys != 0 && pmm_frame_acquire(phys) == 0) {
        return phys;
    }

    uintptr_t candidate = pmm_alloc_user_page();
    if (candidate == 0) return 0;
    uint8_t* dst = physical_to_kernel(candidate);
    zero_page_words(dst);
    for (size_t i = 0; i < code_len; i++) dst[i] = code[i];
    mmu_sync_instruction_page(candidate);

    uint64_t flags = spinlock_acquire_irqsave(&g_shared_trampolines.lock);
    phys = *slot;
    if (phys == 0) {
        // Retain 1 permanent kernel ref + 1 mapping ref for this caller.
        if (pmm_frame_acquire(candidate) == 0) {
            __atomic_store_n(slot, candidate, __ATOMIC_RELEASE);
            phys = candidate;
            candidate = 0;
        }
    } else if (pmm_frame_acquire(phys) != 0) {
        phys = 0;
    }
    spinlock_release(&g_shared_trampolines.lock);
    spinlock_irq_restore(flags);

    if (phys != 0) {
        if (candidate != 0) pmm_free_page(candidate);
        return phys;
    }
    // Fallback to private trampoline page if shared refcount saturated.
    return candidate;
}

int process_publish_area(AddressSpace* as, const VmAreaSpec* spec) {
    uint64_t irq_state = vm_address_lock(&as->vm);
    NevaStatus status = vm_area_insert(&as->vm.areas, spec);
    vm_address_unlock(&as->vm, irq_state);
    return status == NEVA_STATUS_OK ? 0 : -1;
}

static int validate_startup_info(const NevaStartupInfoV1* info) {
    if (info->magic != NEVA_STARTUP_INFO_MAGIC
        || info->version != NEVA_SERVICE_ABI_VERSION
        || info->header_size != sizeof(*info)
        || info->total_size < sizeof(*info)
        || info->total_size > USER_PAGE_SIZE
        || info->handle_count > NEVA_STARTUP_MAX_HANDLES
        || info->string_bytes > NEVA_STARTUP_MAX_STRING_BYTES
        || info->handles_offset != sizeof(*info)
        || info->strings_offset
               != info->handles_offset
                    + info->handle_count * sizeof(NevaStartupHandleV1)
        || info->total_size != info->strings_offset + info->string_bytes
        || info->generation == UINT32_MAX) {
        return -1;
    }
    return 0;
}

int process_copy_startup_info(AddressSpace* destination, AddressSpace* source,
                              uint32_t process_id, int required) {
    if (!destination || !source || process_id == 0) return -1;

    uintptr_t physical = pmm_alloc_user_page();
    if (physical == 0) return -1;
    uint8_t* page = physical_to_kernel(physical);
    if (copy_from_user(source, page, USER_STARTUP_INFO_BASE,
                       USER_PAGE_SIZE) < 0) {
        pmm_free_page(physical);
        return required ? -1 : 0;
    }

    NevaStartupInfoV1* info = (NevaStartupInfoV1*)page;
    if (validate_startup_info(info) < 0) {
        pmm_free_page(physical);
        return -1;
    }
    info->generation++;
    info->process_id = process_id;
    info->boot_nonce = prng_next();

    VmAreaSpec spec = {
        .start = USER_STARTUP_INFO_BASE,
        .end = USER_STARTUP_INFO_BASE + USER_PAGE_SIZE,
        .prot = VM_PROT_READ,
        .max_prot = VM_PROT_READ,
        .map_flags = VM_MAP_PRIVATE | VM_MAP_DONTFORK,
        .attributes = VM_AREA_RESERVED,
        .kind = VM_AREA_ANONYMOUS,
        .owner_id = VM_OWNER_STARTUP_INFO,
    };
    if (process_publish_area(destination, &spec) < 0
        || mmu_map_page(destination, USER_STARTUP_INFO_BASE, physical,
                        PTE_USER_PRIVATE_RO) < 0) {
        pmm_free_page(physical);
        return -1;
    }
    return 0;
}

int process_copy_exec_info(AddressSpace* destination, AddressSpace* source,
                           uintptr_t user_source, size_t length) {
    if (!destination || !source || !user_source || length == 0
        || length > USER_PAGE_SIZE) {
        return -1;
    }
    uintptr_t physical = pmm_alloc_committed_page();
    if (!physical) return -1;
    uint8_t* page = physical_to_kernel(physical);
    zero_page_words(page);
    if (copy_from_user(source, page, user_source, length) < 0) {
        pmm_free_page(physical);
        return -1;
    }
    VmAreaSpec info = {
        .start = USER_EXEC_INFO_BASE,
        .end = USER_EXEC_INFO_BASE + USER_PAGE_SIZE,
        .prot = VM_PROT_READ,
        .max_prot = VM_PROT_READ,
        .map_flags = VM_MAP_PRIVATE | VM_MAP_DONTFORK,
        .attributes = VM_AREA_RESERVED,
        .kind = VM_AREA_ANONYMOUS,
        .owner_id = VM_OWNER_EXEC_INFO,
    };
    if (process_publish_area(destination, &info) < 0
        || mmu_map_page(destination, USER_EXEC_INFO_BASE, physical,
                        PTE_USER_PRIVATE_RO) < 0) {
        pmm_free_page(physical);
        return -1;
    }
    return 0;
}

static int map_user_stack_areas(AddressSpace* as) {
    VmAreaSpec stack_guard = {
        .start = USER_STACK_GUARD_BASE,
        .end = USER_STACK_BASE,
        .prot = VM_PROT_NONE,
        .max_prot = VM_PROT_NONE,
        .map_flags = VM_MAP_PRIVATE | VM_MAP_INHERIT,
        .attributes = VM_AREA_RESERVED,
        .kind = VM_AREA_GUARD,
        .owner_id = VM_OWNER_STACK_GUARD,
    };
    VmAreaSpec stack = {
        .start = USER_STACK_BASE,
        .end = USER_STACK_TOP,
        .prot = VM_PROT_READ | VM_PROT_WRITE,
        .max_prot = VM_PROT_READ | VM_PROT_WRITE,
        .map_flags = VM_MAP_PRIVATE | VM_MAP_INHERIT,
        .attributes = VM_AREA_GROW_DOWN | VM_AREA_RESERVED,
        .kind = VM_AREA_STACK,
        .owner_id = VM_OWNER_STACK,
    };
    if (process_publish_area(as, &stack_guard) < 0
        || process_publish_area(as, &stack) < 0) {
        return -1;
    }
    return 0;
}

static int map_trampoline_page(AddressSpace* as, uintptr_t base,
                               uint32_t owner_id, const uint8_t* code,
                               size_t code_len, const char* label) {
    VmAreaSpec spec = {
        .start = base,
        .end = base + USER_PAGE_SIZE,
        .prot = VM_PROT_READ | VM_PROT_EXEC,
        .max_prot = VM_PROT_READ | VM_PROT_EXEC,
        .map_flags = VM_MAP_PRIVATE | VM_MAP_INHERIT,
        .attributes = VM_AREA_RESERVED,
        .kind = VM_AREA_TRAMPOLINE,
        .owner_id = owner_id,
    };
    if (process_publish_area(as, &spec) < 0) return -1;

    uintptr_t* slot = (owner_id == VM_OWNER_EXIT_TRAMPOLINE)
        ? &g_shared_trampolines.exit_trampoline_phys
        : &g_shared_trampolines.sig_trampoline_phys;
    uintptr_t phys = acquire_shared_trampoline(slot, code, code_len);
    if (phys == 0) {
        (void)label;
        LOG_ERROR0("process image: failed to allocate trampoline\n");
        return -1;
    }

    if (mmu_map_page(as, base, phys, PTE_USER_PRIVATE_RX) < 0) {
        (void)pmm_frame_mapping_release(phys);
        return -1;
    }
    return 0;
}

#define USER_ARGV_MAX_TOKENS 128

static int scan_argv_tokens(const uint8_t* buf, size_t len,
                            uint16_t expected_argc, int nul_separated,
                            size_t* out_string_bytes, int* out_argc) {
    size_t offset = 0;
    size_t string_bytes = 0;
    int argc = 0;

    while (offset < len) {
        if (!nul_separated) {
            while (offset < len && buf[offset] == ' ') offset++;
            if (offset == len) break;
        }
        if (argc == USER_ARGV_MAX_TOKENS) return -1;

        size_t start = offset;
        if (nul_separated) {
            while (offset < len && buf[offset] != 0) offset++;
            if (offset == len) return -1;
        } else {
            while (offset < len && buf[offset] != ' ') offset++;
        }
        size_t tok_len = offset - start;
        string_bytes += tok_len + 1;
        argc++;
        if (nul_separated) offset++;
    }
    if (nul_separated && argc != expected_argc) return -1;

    *out_string_bytes = string_bytes;
    *out_argc = argc;
    return 0;
}

static int map_argv_page(AddressSpace* as, const uint8_t* buf, size_t len,
                         int nul_separated, int argc, size_t ptr_area) {
    VmAreaSpec argv = {
        .start = USER_ARGV_BASE,
        .end = USER_ARGV_BASE + USER_PAGE_SIZE,
        .prot = VM_PROT_READ | VM_PROT_WRITE,
        .max_prot = VM_PROT_READ | VM_PROT_WRITE,
        .map_flags = VM_MAP_PRIVATE | VM_MAP_INHERIT,
        .attributes = VM_AREA_RESERVED,
        .kind = VM_AREA_ANONYMOUS,
        .owner_id = VM_OWNER_ARGV,
    };
    if (process_publish_area(as, &argv) < 0) return -1;

    uintptr_t argv_phys = pmm_alloc_committed_page();
    if (!argv_phys) return -1;

    uint8_t* page = physical_to_kernel(argv_phys);
    zero_page_words(page);

    size_t str_offset = ptr_area;
    uintptr_t* ptrs = (uintptr_t*)page;
    size_t offset = 0;
    int idx = 0;
    while (offset < len && idx < argc) {
        if (!nul_separated) {
            while (offset < len && buf[offset] == ' ') offset++;
            if (offset == len) break;
        }
        ptrs[idx] = USER_ARGV_BASE + str_offset;
        size_t start = offset;
        if (nul_separated) {
            while (offset < len && buf[offset] != 0) offset++;
        } else {
            while (offset < len && buf[offset] != ' ') offset++;
        }
        for (size_t j = start; j < offset; j++) {
            page[str_offset++] = buf[j];
        }
        page[str_offset++] = '\0';
        idx++;
        if (nul_separated) offset++;
    }
    ptrs[argc] = 0;

    if (mmu_map_page(as, USER_ARGV_BASE, argv_phys, PTE_USER_PRIVATE_RW) < 0) {
        pmm_free_page(argv_phys);
        return -1;
    }
    return 0;
}

static int setup_user_address_space_common(AddressSpace* as,
                                           const uint8_t* argv_buf,
                                           size_t argv_len,
                                           uint16_t expected_argc,
                                           int nul_separated, int* out_argc) {
    if (!as || !out_argc || (argv_len > 0 && !argv_buf)) return -1;

    if (map_user_stack_areas(as) < 0) return -1;

    size_t exit_len = 0;
    const uint8_t* exit_code = arch_user_exit_trampoline(&exit_len);
    if (map_trampoline_page(as, USER_TRAMPOLINE_BASE, VM_OWNER_EXIT_TRAMPOLINE,
                            exit_code, exit_len, "exit") < 0) {
        return -1;
    }

    size_t sig_len = 0;
    const uint8_t* sig_code = arch_user_signal_trampoline(&sig_len);
    if (map_trampoline_page(as, USER_SIGTRAMP_BASE, VM_OWNER_SIGNAL_TRAMPOLINE,
                            sig_code, sig_len, "signal") < 0) {
        return -1;
    }

    int actual_argc = 0;
    if (argv_buf && argv_len > 0) {
        size_t string_bytes = 0;
        if (scan_argv_tokens(argv_buf, argv_len, expected_argc, nul_separated,
                             &string_bytes, &actual_argc) < 0) {
            return -1;
        }
        size_t ptr_area = (size_t)(actual_argc + 1) * sizeof(uintptr_t);
        if (ptr_area > MMU_PAGE_SIZE || string_bytes > MMU_PAGE_SIZE - ptr_area) {
            return -1;
        }
        if (map_argv_page(as, argv_buf, argv_len, nul_separated,
                          actual_argc, ptr_area) < 0) {
            return -1;
        }
    }

    *out_argc = actual_argc;
    return 0;
}

int process_setup_user_address_space(AddressSpace* as, const char* argv_buf,
                                     size_t argv_len, int* out_argc) {
    return setup_user_address_space_common(
        as, (const uint8_t*)argv_buf, argv_len, 0, 0, out_argc);
}

int process_setup_user_address_space_vector(AddressSpace* as,
                                            const uint8_t* argument_bytes,
                                            size_t argument_length,
                                            uint16_t argument_count,
                                            int* out_argc) {
    if ((argument_length == 0) != (argument_count == 0)) return -1;
    return setup_user_address_space_common(
        as, argument_bytes, argument_length, argument_count, 1, out_argc);
}

void thread_format_comm_from_argv(char out[16], const char* argv_buf,
                                  size_t argv_len, const char* fallback) {
    if (!out) return;
    for (size_t i = 0; i < 16U; i++) out[i] = '\0';

    const char* token_start = NULL;
    size_t token_len = 0;
    if (argv_buf && argv_len > 0) {
        size_t start = 0;
        while (start < argv_len && (argv_buf[start] == ' ' || argv_buf[start] == '\t')) {
            start++;
        }
        size_t end = start;
        while (end < argv_len && argv_buf[end] != '\0' && argv_buf[end] != ' '
               && argv_buf[end] != '\t') {
            end++;
        }
        if (end > start) {
            size_t base = start;
            for (size_t pos = start; pos < end; pos++) {
                if (argv_buf[pos] == '/' && pos + 1U < end) base = pos + 1U;
            }
            token_start = argv_buf + base;
            token_len = end - base;
        }
    }
    if (!token_start || token_len == 0) {
        if (!fallback) fallback = "neva";
        token_start = fallback;
        while (token_start[token_len] && token_len < 15U) token_len++;
    }
    if (token_len > 15U) token_len = 15U;
    for (size_t i = 0; i < token_len; i++) {
        char ch = token_start[i];
        out[i] = (ch >= 0x20 && ch <= 0x7E) ? ch : '?';
    }
    out[token_len] = '\0';
}

void thread_set_comm_from_argv(NevaThread* thread, const char* argv_buf,
                               size_t argv_len, const char* fallback) {
    if (!thread) return;
    thread_format_comm_from_argv(thread->comm, argv_buf, argv_len, fallback);
}
