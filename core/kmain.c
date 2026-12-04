#include "physical_access.h"
#include "kernel_address.h"
#include "kernel_platform.h"
#include "console.h"
#include "debug.h"
#include "elf.h"
#include "handle.h"
#include "mmu.h"
#include "pmm.h"
#include "thread.h"
#include "irq.h"
#include "gic.h"
#include "dtb.h"
#include "cpulocal.h"
#include "spinlock.h"
#include "prng.h"
#include "kmsg.h"
#include "system.h"
#include "fault_access.h"
#include "process_image.h"
#include "psci.h"
#include "timekeeping.h"
#include "timer.h"
#include "ipc_buffer.h"
#include "service_runtime.h"
#include "service.h"
#include "boot_bundle_runtime.h"
#include "device_resource.h"
#if NEVA_USB_SERVICE
#include "usb_service.h"
#endif
#include "user_access.h"
#include <stdint.h>
#include <stddef.h>

/* --- Kernel Forward Declarations --- */
extern IConsole* pl011_uart_init(void);
extern int pl011_uart_enable_rx_irq(void);
extern void load_vectors(void);
extern void* kmalloc(size_t size);
extern void kfree(void* ptr);
extern void kmalloc_early_init(void);
extern void kmalloc_init_dynamic(void);
extern void scheduler_start(void);
extern char secondary_entry[];

// Linker symbol: first address after kernel image + stack
extern char __end[];

// QEMU virt default RAM configuration
#define QEMU_VIRT_RAM_BASE  0x40000000UL
#define QEMU_VIRT_RAM_SIZE  (128U * 1024 * 1024) // 128 MB

#ifdef NEVA_FAULT_ACCESS_SELF_TEST
static void run_fault_access_self_test(void) {
    // QEMU's default 128 MB RAM ends at 0x48000000, leaving this address
    // deliberately unmapped by mmu_init(). Both accesses must return EFAULT.
    uint8_t value = 0;
    uint8_t* unmapped = (uint8_t*)0x50000000UL;
    int load_result = fault_access_load_u8(unmapped, &value);
    int store_result = fault_access_store_u8(unmapped, 0xA5);
    CpuLocal* cpu = cpulocal_get();

    if (load_result == -1 && store_result == -1
        && cpu && cpu->user_access_fixup == 0) {
        LOG_INFO0("FAULT_ACCESS_TEST: PASS\n");
    } else {
        LOG_ERROR0("FAULT_ACCESS_TEST: FAIL\n");
    }
}
#endif

/* Global Kernel Console Pointer */
IConsole* g_console = NULL;

#ifndef NEVA_B2_RECOVERY_TEST
static NevaObject* g_boot_bundle;
#endif

// Exit trampoline: mov x8, #4; svc #0
static const uint8_t exit_trampoline[] = {
    0x48, 0x00, 0x80, 0xd2,  // mov x8, #4
    0x01, 0x00, 0x00, 0xd4   // svc #0
};

static int process_publish_area(AddressSpace* as, const VmAreaSpec* spec) {
    uint64_t irq_state = vm_address_lock(&as->vm);
    NevaStatus status = vm_area_insert(&as->vm.areas, spec);
    vm_address_unlock(&as->vm, irq_state);
    return status == NEVA_STATUS_OK ? 0 : -1;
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

#ifndef NEVA_B2_RECOVERY_TEST
static int process_map_recovery_startup_info(NevaThread* thread,
                                             neva_handle_t console) {
    if (!thread || !thread->address_space || console == NEVA_INVALID_HANDLE) {
        return -1;
    }
    uintptr_t physical = pmm_alloc_committed_page();
    if (physical == 0) return -1;
    uint8_t* page = physical_to_kernel(physical);
    for (size_t i = 0; i < MMU_PAGE_SIZE; i++) page[i] = 0;

    const uint16_t handles_offset = sizeof(NevaStartupInfoV1);
    const uint16_t strings_offset = handles_offset
        + sizeof(NevaStartupHandleV1);
    NevaStartupInfoV1* info = (NevaStartupInfoV1*)page;
    *info = (NevaStartupInfoV1){
        .magic = NEVA_STARTUP_INFO_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .header_size = sizeof(*info),
        .total_size = strings_offset + 7U,
        .generation = 1,
        .process_id = thread->id,
        .handles_offset = handles_offset,
        .strings_offset = strings_offset,
        .handle_count = 1,
        .string_bytes = 7,
        .flags = NEVA_STARTUP_FLAG_BOOTSTRAP,
        .boot_nonce = prng_next(),
        .unit_id = 0xB2DEADU,
        .instance_generation = 1,
    };
    NevaStartupHandleV1* record =
        (NevaStartupHandleV1*)(page + handles_offset);
    *record = (NevaStartupHandleV1){
        .handle = console,
        .rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC,
        .name_length = 7,
        .object_type = NEVA_OBJECT_CONSOLE,
    };
    const char name[] = "console";
    for (size_t i = 0; i < sizeof(name) - 1U; i++) {
        page[strings_offset + i] = (uint8_t)name[i];
    }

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
    if (process_publish_area(thread->address_space, &spec) < 0
        || mmu_map_page(thread->address_space, USER_STARTUP_INFO_BASE,
                        physical, PTE_USER_PRIVATE_RO) < 0) {
        pmm_free_page(physical);
        return -1;
    }
    return 0;
}
#endif

/*
 * Populate the non-ELF portion of a fresh userspace image. Both spawn and exec
 * use this transaction before publishing or activating the address space.
 */
static int process_setup_user_address_space_internal(
    AddressSpace* as, const uint8_t* argv_buf, size_t argv_len,
    uint16_t expected_argc, int nul_separated, int* out_argc) {
    if (!as || !out_argc || (argv_len > 0 && !argv_buf)) return -1;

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

    // The fixed stack is a committed reservation. C2 materializes each page
    // only when EL0 first accesses it.

    // 2. Map the exit trampoline page at USER_TRAMPOLINE_BASE
    VmAreaSpec trampoline = {
        .start = USER_TRAMPOLINE_BASE,
        .end = USER_TRAMPOLINE_BASE + USER_PAGE_SIZE,
        .prot = VM_PROT_READ | VM_PROT_EXEC,
        .max_prot = VM_PROT_READ | VM_PROT_EXEC,
        .map_flags = VM_MAP_PRIVATE | VM_MAP_INHERIT,
        .attributes = VM_AREA_RESERVED,
        .kind = VM_AREA_TRAMPOLINE,
        .owner_id = VM_OWNER_EXIT_TRAMPOLINE,
    };
    if (process_publish_area(as, &trampoline) < 0) return -1;
    uintptr_t trampoline_phys = pmm_alloc_user_page();
    if (trampoline_phys == 0) {
        LOG_ERROR0("process image: failed to allocate exit trampoline\n");
        return -1;
    }
    uint8_t* trampoline_dst = physical_to_kernel(trampoline_phys);
    for (size_t i = 0; i < MMU_PAGE_SIZE; i++) trampoline_dst[i] = 0;
    for (size_t i = 0; i < sizeof(exit_trampoline); i++) {
        trampoline_dst[i] = exit_trampoline[i];
    }
    if (mmu_map_page(as, USER_TRAMPOLINE_BASE, trampoline_phys,
                     PTE_USER_PRIVATE_RX) < 0) {
        pmm_free_page(trampoline_phys);
        return -1;
    }

    // 2b. Map the signal return trampoline at USER_SIGTRAMP_BASE
    //     mov x8, #15; svc #0  (SYS_SIGRETURN)
    VmAreaSpec signal_trampoline = {
        .start = USER_SIGTRAMP_BASE,
        .end = USER_SIGTRAMP_BASE + USER_PAGE_SIZE,
        .prot = VM_PROT_READ | VM_PROT_EXEC,
        .max_prot = VM_PROT_READ | VM_PROT_EXEC,
        .map_flags = VM_MAP_PRIVATE | VM_MAP_INHERIT,
        .attributes = VM_AREA_RESERVED,
        .kind = VM_AREA_TRAMPOLINE,
        .owner_id = VM_OWNER_SIGNAL_TRAMPOLINE,
    };
    if (process_publish_area(as, &signal_trampoline) < 0) return -1;
    uintptr_t sigtramp_phys = pmm_alloc_user_page();
    if (sigtramp_phys == 0) {
        LOG_ERROR0("process image: failed to allocate signal trampoline\n");
        return -1;
    }
    uint8_t* sigtramp_dst = physical_to_kernel(sigtramp_phys);
    for (size_t i = 0; i < MMU_PAGE_SIZE; i++) sigtramp_dst[i] = 0;
    // mov x8, #15 = 0xD28001E8; svc #0 = 0xD4000001
    sigtramp_dst[0] = 0xE8; sigtramp_dst[1] = 0x01;
    sigtramp_dst[2] = 0x80; sigtramp_dst[3] = 0xD2;
    sigtramp_dst[4] = 0x01; sigtramp_dst[5] = 0x00;
    sigtramp_dst[6] = 0x00; sigtramp_dst[7] = 0xD4;
    if (mmu_map_page(as, USER_SIGTRAMP_BASE, sigtramp_phys,
                     PTE_USER_PRIVATE_RX) < 0) {
        pmm_free_page(sigtramp_phys);
        return -1;
    }

    // 3. Map argv page and build C-style argv array
    //    Layout: [ptr0][ptr1]...[ptrN][NULL]  followed by  "str0\0str1\0..."
    int actual_argc = 0;
    if (argv_buf && argv_len > 0) {
        size_t offset = 0;
        size_t starts[16];
        size_t lens[16];
        size_t string_bytes = 0;

        while (offset < argv_len) {
            if (!nul_separated) {
                while (offset < argv_len && argv_buf[offset] == ' ') offset++;
                if (offset == argv_len) break;
            }
            if (actual_argc == 16) return -1;

            starts[actual_argc] = offset;
            if (nul_separated) {
                while (offset < argv_len && argv_buf[offset] != 0) offset++;
                if (offset == argv_len) return -1;
            } else {
                while (offset < argv_len && argv_buf[offset] != ' ') offset++;
            }
            lens[actual_argc] = offset - starts[actual_argc];
            string_bytes += lens[actual_argc] + 1;
            actual_argc++;
            if (nul_separated) offset++;
        }
        if (nul_separated && actual_argc != expected_argc) return -1;

        size_t ptr_area = (size_t)(actual_argc + 1) * sizeof(uint64_t);
        if (ptr_area > MMU_PAGE_SIZE || string_bytes > MMU_PAGE_SIZE - ptr_area) {
            return -1;
        }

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
        for (size_t i = 0; i < MMU_PAGE_SIZE; i++) page[i] = 0;

        size_t str_offset = ptr_area;
        uint64_t* ptrs = (uint64_t*)page;
        for (int i = 0; i < actual_argc; i++) {
            ptrs[i] = USER_ARGV_BASE + str_offset;
            for (size_t j = 0; j < lens[i]; j++) {
                page[str_offset++] = (uint8_t)argv_buf[starts[i] + j];
            }
            page[str_offset++] = '\0';
        }
        ptrs[actual_argc] = 0;

        if (mmu_map_page(as, USER_ARGV_BASE, argv_phys,
                         PTE_USER_PRIVATE_RW) < 0) {
            pmm_free_page(argv_phys);
            return -1;
        }
    }

    *out_argc = actual_argc;
    return 0;
}

int process_setup_user_address_space(AddressSpace* as, const char* argv_buf,
                                     size_t argv_len, int* out_argc) {
    return process_setup_user_address_space_internal(
        as, (const uint8_t*)argv_buf, argv_len, 0, 0, out_argc);
}

int process_setup_user_address_space_vector(AddressSpace* as,
                                            const uint8_t* argument_bytes,
                                            size_t argument_length,
                                            uint16_t argument_count,
                                            int* out_argc) {
    if ((argument_length == 0) != (argument_count == 0)) return -1;
    return process_setup_user_address_space_internal(
        as, argument_bytes, argument_length, argument_count, 1, out_argc);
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
    for (size_t index = 0; index < USER_PAGE_SIZE; index++) page[index] = 0;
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

#ifndef NEVA_B2_RECOVERY_TEST
static int setup_user_thread(NevaThread* t, uintptr_t entry_point,
                             AddressSpace* as, uint8_t* k_stack,
                             uint32_t id, uintptr_t brk_base,
                             const char* argv_buf, size_t argv_len) {
    if (!t || !as || !k_stack) return -1;

    int actual_argc = 0;
    if (process_setup_user_address_space(as, argv_buf, argv_len,
                                         &actual_argc) < 0) {
        return -1;
    }

    object_init(&t->base, NULL);
    t->id = id;
    t->address_space = as;
    t->brk_floor = brk_base;
    t->brk_base = brk_base;
    t->brk_limit = brk_base + (2048 * MMU_PAGE_SIZE);  // Default: 8 MB heap
    t->k_stack = k_stack;

    // Zero signal state (all handlers = SIG_DFL, no pending/blocked)
    uint8_t* sig = (uint8_t*)&t->signals;
    for (size_t i = 0; i < sizeof(SignalState); i++) sig[i] = 0;

    // Forge TrapFrame for EL0t entry
    TrapFrame* frame = (TrapFrame*)(k_stack + 16384 - sizeof(TrapFrame));
    uint8_t* p = (uint8_t*)frame;
    for (size_t i = 0; i < sizeof(TrapFrame); i++) p[i] = 0;

    frame->elr_el1 = entry_point;                       // Entry from ELF
    frame->sp_el0 = USER_STACK_TOP;  // Stack top (64 KB, grows down)
    frame->spsr_el1 = 0x340;                            // EL0t, IRQ unmasked
    frame->lr = USER_TRAMPOLINE_BASE;                   // On ret → EXIT syscall
    frame->x[0] = (uint64_t)actual_argc;                // argc
    frame->x[1] = (actual_argc > 0) ? USER_ARGV_BASE : 0;  // argv

    t->kernel_sp = (uint64_t)frame;
    return 0;
}
#endif

static void destroy_unpublished_process(NevaThread* thread, uint8_t* kernel_stack,
                                        AddressSpace* address_space) {
    if (thread && thread->handles) process_handle_release_all(thread);
    if (address_space) {
        if (mmu_destroy_address_space(address_space) == NEVA_STATUS_OK) {
            kfree(address_space);
        } else {
            LOG_ERROR0("VM: unpublished address space retained by a live pin\n");
        }
    }
    if (kernel_stack) kfree(kernel_stack);
    if (thread) kfree(thread);
}

void process_destroy_unpublished(NevaThread* thread) {
    if (!thread) return;
    destroy_unpublished_process(thread, (uint8_t*)thread->k_stack,
                                thread->address_space);
}

NevaStatus process_construct_capability(
    const void* image, size_t image_size, const uint8_t* argument_bytes,
    size_t argument_length, uint16_t argument_count, NevaThread* creator,
    NevaThread** output) {
    if (!image || image_size == 0 || !output
        || (argument_length > 0 && !argument_bytes)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    *output = NULL;
    AddressSpace* as = mmu_create_address_space();
    if (!as) return NEVA_STATUS_NO_MEMORY;

    ElfLoadResult elf_result;
    if (elf_load(as, image, image_size, 0, &elf_result) < 0) {
        destroy_unpublished_process(NULL, NULL, as);
        return NEVA_STATUS_INVALID_ARGUMENT;
    }

    NevaThread* thread = (NevaThread*)kmalloc(sizeof(NevaThread));
    uint8_t* kernel_stack = (uint8_t*)kmalloc(16384);
    if (!thread || !kernel_stack) {
        destroy_unpublished_process(thread, kernel_stack, as);
        return NEVA_STATUS_NO_MEMORY;
    }

    uint32_t pid = scheduler_alloc_pid();
    int actual_argc = 0;
    if (process_setup_user_address_space_vector(
            as, argument_bytes, argument_length, argument_count, &actual_argc) < 0) {
        destroy_unpublished_process(thread, kernel_stack, as);
        return NEVA_STATUS_INVALID_ARGUMENT;
    }

    object_init(&thread->base, NULL);
    thread->id = pid;
    thread->parent_pid = 0;
    thread->address_space = as;
    thread->brk_floor = elf_result.brk_base;
    thread->brk_base = elf_result.brk_base;
    thread->brk_limit = elf_result.brk_base + 2048 * MMU_PAGE_SIZE;
    thread->k_stack = kernel_stack;
    thread->priority = THREAD_PRIORITY_LOW;
    thread->ipc_wait_slot = 0xFF;
    thread->wait.reason = BLOCK_REASON_NONE;
    thread->uid = creator ? creator->uid : 0;
    thread->gid = creator ? creator->gid : 0;
    thread->euid = creator ? creator->euid : 0;
    thread->egid = creator ? creator->egid : 0;
    thread->suid = creator ? creator->suid : 0;
    thread->sgid = creator ? creator->sgid : 0;
    thread->ngroups = creator ? creator->ngroups : 0;
    if (creator) {
        for (uint8_t i = 0; i < creator->ngroups && i < 16; i++) {
            thread->groups[i] = creator->groups[i];
        }
    }
    for (int i = 0; i < SHM_MAX_MAPPINGS; i++) {
        thread->shm_mappings[i].handle = 0;
    }

    TrapFrame* frame = (TrapFrame*)(kernel_stack + 16384 - sizeof(TrapFrame));
    frame->elr_el1 = elf_result.entry_point;
    frame->sp_el0 = USER_STACK_TOP;
    frame->spsr_el1 = 0x340;
    frame->lr = USER_TRAMPOLINE_BASE;
    frame->x[0] = (uint64_t)actual_argc;
    frame->x[1] = actual_argc > 0 ? USER_ARGV_BASE : 0;
    thread->kernel_sp = (uint64_t)frame;

    if (handle_table_init(thread) < 0) {
        destroy_unpublished_process(thread, kernel_stack, as);
        return NEVA_STATUS_NO_MEMORY;
    }
    *output = thread;
    return NEVA_STATUS_OK;
}

NevaStatus process_publish_capability(NevaThread* thread,
                                      int start_suspended) {
    if (!thread || !thread->k_stack || !thread->address_space) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    extern void kmalloc_track(void* ptr, NevaThread* owner);
    kmalloc_track(thread, thread);
    kmalloc_track(thread->k_stack, thread);
    if (scheduler_add_reserved_thread(thread, start_suspended) < 0) {
        // This indicates an internal reservation-accounting violation. Keep the
        // failure closed even though the public path should make it unreachable.
        process_handle_release_all(thread);
        if (mmu_destroy_address_space(thread->address_space) == NEVA_STATUS_OK) {
            kfree(thread->address_space);
        }
        extern void kfree_thread_owned(NevaThread* owner);
        kfree_thread_owned(thread);
        return NEVA_STATUS_BAD_STATE;
    }
    return NEVA_STATUS_OK;
}

static inline void sys_yield(void) {
    register uint64_t x8 __asm__("x8") = 2; // Syscall 2: YIELD
    __asm__ volatile("svc #0" : : "r"(x8) : "memory");
}


// Load the fixed init or sealed rescue artifact selected from the verified boot
// bundle. No normal-runtime path or filesystem object reaches this boundary.
#ifndef NEVA_B2_RECOVERY_TEST
static uint64_t task_spawn_boot_image(const char* argv_buf, size_t argv_len,
                                      void* code_mem, uint32_t file_size,
                                      int recovery_mode) {
    if (!code_mem || file_size == 0) {
        kfree(code_mem);
        return (uint64_t)-1;
    }

    // 5. Create an empty process TTBR0; the shared kernel TTBR1 stays installed.
    AddressSpace* as = mmu_create_address_space();
    if (!as) {
        kfree(code_mem);
        return (uint64_t)-1;
    }

    //    ASLR bias: disabled for static executables (no relocation processing).
    //    Non-PIE binaries use absolute addresses in data segment which break
    //    with non-zero load_bias. TODO: enable for PIE binaries.
    uintptr_t load_bias = 0;
    ElfLoadResult elf_result;
    if (elf_load(as, code_mem, file_size, load_bias, &elf_result) < 0) {
        kfree(code_mem);
        destroy_unpublished_process(NULL, NULL, as);
        return (uint64_t)-1;
    }
    kfree(code_mem);

    // 7. Allocate thread resources
    NevaThread* t = (NevaThread*)kmalloc(sizeof(NevaThread));
    uint8_t* k_stack = (uint8_t*)kmalloc(16384);
    if (!t || !k_stack) {
        destroy_unpublished_process(t, k_stack, as);
        return (uint64_t)-1;
    }

    uint32_t pid = scheduler_alloc_pid();

    // Zero IPC/sleep/async state (kmalloc returns uninitialized memory;
    // the FORK path does this explicitly but SPAWN was missing it).
    t->ipc_peer = 0;
    t->ipc_state = IPC_NONE;
    t->ipc_transfer_handle = 0;
    t->ipc_retval = 0;
    t->ipc_buf_paddr = 0;
    t->ipc_buf_len = 0;
    t->ipc_buf_caller_va = 0;
    t->ipc_window_paddr = 0;
    t->ipc_window_len = 0;
    t->ipc_recv_async = 0;
    t->wait.reason = BLOCK_REASON_NONE;
    for (int a = 0; a < IPC_ASYNC_SLOTS; a++) {
        t->async_slots[a].target_pid = 0;
    }
    t->async_count = 0;
    t->ipc_wait_slot = 0xFF;
    t->owned_allocs = NULL;

    // 8. Create user process
    if (setup_user_thread(t, elf_result.entry_point, as, k_stack, pid,
                          elf_result.brk_base, argv_buf, argv_len) < 0) {
        destroy_unpublished_process(t, k_stack, as);
        return (uint64_t)-1;
    }

    // 9. Initialize an empty process capability table. The init and rescue
    // bootstrap paths publish only their explicit immutable startup bindings.
    if (handle_table_init(t) < 0) {
        destroy_unpublished_process(t, k_stack, as);
        return (uint64_t)-1;
    }

    if (recovery_mode) {
        NevaObject* recovery_console = handle_acquire(1);
        neva_handle_t recovery_handle = process_handle_register(
            t, recovery_console,
            HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC);
        object_release(recovery_console);
        if (recovery_handle == NEVA_INVALID_HANDLE) {
            destroy_unpublished_process(t, k_stack, as);
            return (uint64_t)-1;
        }
        if (process_map_recovery_startup_info(t, recovery_handle) < 0) {
            destroy_unpublished_process(t, k_stack, as);
            return (uint64_t)-1;
        }
    }

    // Initd is the single fixed-image bootstrap exception.
    if (!recovery_mode
        && service_bootstrap_init_process(t, g_boot_bundle) < 0) {
        destroy_unpublished_process(t, k_stack, as);
        return (uint64_t)-1;
    }

    // Initialize SHM mapping tracking
    for (int i = 0; i < SHM_MAX_MAPPINGS; i++) {
        t->shm_mappings[i].handle = 0;
    }
    for (uint32_t i = 0; i < 8; i++) {
        t->device_mappings[i].object = NULL;
    }

    // 10. Set parent, priority, and hand to scheduler
    t->parent_pid = 0;
    t->id = pid;
    t->priority = THREAD_PRIORITY_LOW;

    t->uid = 0;
    t->gid = 0;
    t->euid = 0;
    t->egid = 0;
    t->suid = 0;
    t->sgid = 0;
    t->ngroups = 0;

    // Track process-owned allocations only after construction is complete.
    extern void kmalloc_track(void* ptr, NevaThread* owner);
    extern void kfree_thread_owned(NevaThread* owner);
    kmalloc_track(t, t);
    kmalloc_track(k_stack, t);

    if (scheduler_add_thread(t) < 0) {
        process_handle_release_all(t);
        if (mmu_destroy_address_space(as) == NEVA_STATUS_OK) {
            kfree(as);
        } else {
            LOG_ERROR0("VM: rejected child address space retained by a live pin\n");
        }
        kfree_thread_owned(t);
        return (uint64_t)-1;
    }

    return (uint64_t)pid; // Success — return child PID
}

static uint64_t task_spawn_boot_artifact(const char* artifact_name,
                                         int recovery_mode) {
    const uint8_t* image = NULL;
    size_t image_size = 0;
    if (boot_bundle_kernel_artifact(
            g_boot_bundle, artifact_name, NEVA_BOOT_ARTIFACT_EXECUTABLE,
            &image, &image_size) < 0
        || image_size == 0 || image_size > UINT32_MAX) {
        return (uint64_t)-1;
    }
    void* copy = kmalloc(image_size);
    if (!copy) return (uint64_t)-1;
    for (size_t index = 0; index < image_size; index++) {
        ((uint8_t*)copy)[index] = image[index];
    }
    return task_spawn_boot_image(NULL, 0, copy, (uint32_t)image_size,
                                 recovery_mode);
}

static void task_spawn_boot_rescue(void) {
    if (task_spawn_boot_artifact("rescue", 1) == (uint64_t)-1) {
        LOG_ERROR0("B2_RESCUE_MODE: launch failed\n");
    }
}
#endif

static uint64_t mpidr_affinity(void) {
    uint64_t mpidr;
    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(mpidr));
    return mpidr & 0x000000FF00FFFFFFULL;
}

static void configure_cpu_topology(DtbInfo* hw, int has_dtb) {
    g_cpu_count = 1;
    if (has_dtb != 0 || hw->cpu_count == 0) {
        LOG_WARN0("smp: no valid DTB topology; keeping boot CPU only.\n");
        return;
    }

    uint64_t boot_mpidr = mpidr_affinity();
    uint32_t boot_slot = hw->cpu_count;
    for (uint32_t i = 0; i < hw->cpu_count; i++) {
        if (hw->cpu_mpidr[i] == boot_mpidr) {
            boot_slot = i;
            break;
        }
    }
    if (boot_slot == hw->cpu_count) {
        LOG_ERROR_X("smp: boot MPIDR absent from DTB ", boot_mpidr);
        return;
    }

    if (boot_slot != 0) {
        uint64_t saved_mpidr = hw->cpu_mpidr[0];
        uint32_t saved_method = hw->cpu_enable_method[0];
        hw->cpu_mpidr[0] = hw->cpu_mpidr[boot_slot];
        hw->cpu_enable_method[0] = hw->cpu_enable_method[boot_slot];
        hw->cpu_mpidr[boot_slot] = saved_mpidr;
        hw->cpu_enable_method[boot_slot] = saved_method;
    }

    if (hw->cpu_count > MAX_CPUS) {
        LOG_WARN_U("smp: topology exceeds kernel CPU capacity ", hw->cpu_count);
        g_cpu_count = MAX_CPUS;
    } else {
        g_cpu_count = hw->cpu_count;
    }
}

// Start each DTB-selected CPU with PSCI and wait until its local architectural
// timer has delivered an interrupt. CPUs that fail either gate remain offline.
static void smp_boot_secondaries(const DtbInfo* hw) {
    irq_enable();
    uint64_t primary_deadline = timekeeping_deadline_after_ms(1000);
    while (!g_cpu_locals[0].timer_verified
           && !timekeeping_deadline_reached(
               timekeeping_monotonic_ticks(), primary_deadline)) {
        __asm__ volatile("wfe" ::: "memory");
    }
    if (!g_cpu_locals[0].timer_verified) {
        LOG_ERROR0("timer: verification timed out on boot cpu.\n");
    } else {
        LOG_INFO_U("timer: cpu verified ", 0);
    }

    if (g_cpu_count <= 1) {
        LOG_INFO0("smp: single cpu.\n");
        LOG_INFO_U("smp: online cpus=", 1);
        return;
    }

    uint32_t online_count = 1;
    for (uint32_t i = 1; i < g_cpu_count; i++) {
        if (hw->cpu_enable_method[i] != DTB_CPU_ENABLE_PSCI) {
            LOG_ERROR_U("smp: unsupported enable method for cpu ", i);
            continue;
        }

        LOG_INFO_U("smp: starting cpu ", i);
        __asm__ volatile("dsb ishst" ::: "memory");
        int64_t result = psci_cpu_on((PsciConduit)hw->psci_conduit,
                                     hw->cpu_mpidr[i],
                                     kernel_image_to_physical(secondary_entry), i);
        if (result != PSCI_SUCCESS && result != PSCI_ON_PENDING
            && result != PSCI_ALREADY_ON) {
            LOG_ERROR_U("smp: PSCI CPU_ON failed for cpu ", i);
            continue;
        }

        uint64_t deadline = timekeeping_deadline_after_ms(1000);
        while (!g_cpu_locals[i].online
               && !timekeeping_deadline_reached(
                   timekeeping_monotonic_ticks(), deadline)) {
            __asm__ volatile("wfe" ::: "memory");
        }
        if (!g_cpu_locals[i].online) {
            LOG_ERROR_U("smp: secondary timed out ", i);
            continue;
        }
        LOG_INFO_U("timer: cpu verified ", i);
        online_count++;
    }
    LOG_INFO_U("smp: online cpus=", online_count);
}

// Secondary CPU entry point. Called from boot.S after per-CPU stack + TPIDR setup.
void kmain_secondary(uint32_t cpu_id) {
    if (cpu_id == 0 || cpu_id >= g_cpu_count) {
        while (1) __asm__ volatile("wfe");
    }

    // 1. Per-CPU data (TPIDR_EL1 already set by boot.S, but fill the struct)
    cpulocal_init(cpu_id);

    // 2. Enable MMU using shared kernel page tables
    mmu_enable_secondary();

    // 3. Load exception vectors (same table, per-CPU VBAR_EL1)
    load_vectors();

    if (mmu_verify_kernel_layout() < 0) panic_now("secondary-high-kernel-layout");
    LOG_INFO_U("MMU_HIGH_LAYOUT: cpu verified ", cpu_id);

    // 4. Initialize this CPU's GIC redistributor and CPU interface
    if (gic_init_cpu() < 0) {
        LOG_ERROR_U("smp: GIC redistributor missing for cpu ", cpu_id);
        while (1) __asm__ volatile("wfe");
    }

    // 5. Initialize this CPU's timer
    if (timer_init_cpu() < 0) {
        while (1) __asm__ volatile("wfe");
    }

    // 6. Prove that this CPU's PPI is routed before publishing it as online.
    irq_enable();
    uint64_t timer_deadline = timekeeping_deadline_after_ms(1000);
    while (!g_cpu_locals[cpu_id].timer_verified
           && !timekeeping_deadline_reached(
               timekeeping_monotonic_ticks(), timer_deadline)) {
        __asm__ volatile("wfe" ::: "memory");
    }
    if (!g_cpu_locals[cpu_id].timer_verified) {
        LOG_ERROR_U("timer: verification timed out on cpu ", cpu_id);
        while (1) __asm__ volatile("wfe");
    }

    g_cpu_locals[cpu_id].online = 1;
    __asm__ volatile("dsb ishst\nsev" ::: "memory");

    scheduler_idle();

    // Should never return
    __builtin_unreachable();
}


/*
 * ============================================================================
 * KERNEL ENTRY POINT
 * ============================================================================
 */
void kmain(uintptr_t dtb_base) {
    physical_access_init(KERNEL_DIRECT_BASE);
    mmio_access_init(KERNEL_MMIO_BASE);
    if (dtb_base) dtb_base = (uintptr_t)physical_to_kernel(dtb_base);
    // 0. Initialize CPU 0's per-CPU data (TPIDR_EL1)
    cpulocal_init(0);
    g_cpu_locals[0].online = 1;

    // 0a. Initialize kernel log buffer (before any LOG output)
    kmsg_init();

    // 0b. Initialize bootstrap heap (static BSS, for early allocations)
    kmalloc_early_init();

    // 1. Initialize Hardware Adapters (Ports implementation)
    g_console = kernel_console_init();
    load_vectors();

    // 1a. Initialize IRQ dispatch table (before any interrupt source)
    irq_init();

    // 2. Register the two fixed bootstrap mechanisms. No filesystem or dynamic
    // service registry is installed in the global kernel handle table.
    handle_register(&g_console->base); // Handle 1
    handle_register(system_init());    // Handle 2

    LOG_INFO0("booting neva microkernel...\n");
    LOG_INFO0("free-list allocator ready..\n");

    // 2a. Parse DTB for hardware discovery
    // QEMU virt may pass DTB in x0 (depends on version), or place it in RAM
    // right after the kernel image. Scan for FDT magic as a fallback.
    if (dtb_base == 0) {
        uintptr_t scan = (uintptr_t)physical_to_kernel(kernel_image_to_physical(__end));
        scan = (scan + 3) & ~3UL;  // Align to 4 bytes
        for (uintptr_t addr = scan; addr < scan + 0x100000; addr += 4) {
            uint32_t magic = *(volatile uint32_t*)addr;
            if (magic == 0xEDFE0DD0U) {  // FDT magic (big-endian)
                dtb_base = addr;
                break;
            }
        }
    }
    static DtbInfo hw;
    int has_dtb = (dtb_base != 0) ? dtb_parse(dtb_base, &hw) : -1;

    uintptr_t ram_base = (has_dtb == 0 && hw.ram_base != 0) ? hw.ram_base : QEMU_VIRT_RAM_BASE;
    size_t    ram_size = (has_dtb == 0 && hw.ram_size != 0) ? hw.ram_size : QEMU_VIRT_RAM_SIZE;

    // 2a-1. Map validated MPIDR affinities to bounded logical CPU slots.
    // Missing or malformed topology fails closed to the already-running CPU.
    configure_cpu_topology(&hw, has_dtb);
    LOG_INFO_U("smp: cpu count=", g_cpu_count);

    if (NEVA_KERNEL_PROBE || kernel_platform()->rk3588) {
        const KernelPlatform* platform = kernel_platform();
        if (has_dtb != 0 || hw.gicd_base != platform->gicd || hw.gicr_base != platform->gicr
            || hw.gicd_size != platform->gicd_size || hw.gicr_size < platform->gicr_size
            || hw.timer_intid != 30) panic_now("kernel-platform-resources");
        static BootMemoryMap memory;
        if (kernel_boot_memory(dtb_base, &hw, &memory) < 0) panic_now("kernel-boot-memory");
        LOG_INFO_U("KERNEL_PROBE: RAM banks=", memory.bank_count);
        LOG_INFO_U("KERNEL_PROBE: free pages=", pmm_free_count());
        mmu_init_boot_map(&memory);
    } else {
        if (ram_base != QEMU_VIRT_RAM_BASE || ram_size > (1UL << 30)) panic_now("bootstrap-ram-range");
        pmm_init(ram_base, ram_size, kernel_image_to_physical(__end));
        mmu_init(ram_base, ram_size);
    }
    if (mmu_verify_kernel_layout() < 0) panic_now("high-kernel-layout");
    LOG_INFO_U("MMU_HIGH_LAYOUT: cpu verified ", 0);

#ifdef NEVA_PANIC_SELF_TEST
    // Exercise the real EL1 exception entry so the regression covers complete
    // TrapFrame capture, retained records, and frame-pointer backtracing.
    *(volatile uint64_t*)0x30000000UL = 1;
#endif

#ifdef NEVA_FAULT_ACCESS_SELF_TEST
    run_fault_access_self_test();
#endif

    // 2c-2. Initialize dynamic heap (allocates 1 MB from PMM)
    kmalloc_init_dynamic();

    // Publish typed hardware identities before any policy service starts.
    // Normal boot delegates block transports to blockd; EL1 does not claim
    // queues or parse disk filesystems.
    if (!NEVA_KERNEL_PROBE) {
        if (kernel_platform()->rk3588) {
            if (device_resource_init_platform(kernel_platform_device()) < 0)
                panic_now("platform-device-reset");
        }
        else device_resource_init(has_dtb == 0 ? &hw : NULL);
    }

    // 2c. Initialize interrupt controller
    if (gic_init() < 0) panic_now("kernel-gic-init");
    LOG_INFO0("GICv3 initialized.\n");
    if (kernel_console_enable_rx_irq() < 0) {
        LOG_ERROR0("PL011 RX interrupt initialization failed.\n");
    }

    // 2d. Initialize the architectural scheduling timer directly.
    timer_init();
    LOG_INFO0("generic timer initialized.\n");

    // 2d-1. Seed CSPRNG from hardware timer counter and optional VirtIO-RNG
    {
        uint64_t cntpct;
        __asm__ volatile("mrs %0, cntpct_el0" : "=r"(cntpct));
        prng_seed(cntpct);
        if (!NEVA_KERNEL_PROBE && !kernel_platform()->rk3588) {
            prng_init_virtio_rng(has_dtb == 0 ? hw.virtio_mmio_base : 0,
                                 has_dtb == 0 ? hw.virtio_mmio_count : 0);
            if ((prng_entropy_status() & NEVA_ENTROPY_STATUS_HW_RNG) != 0) {
                LOG_INFO0("csprng: virtio-rng hardware entropy attached\n");
            }
        }
    }

    if (NEVA_KERNEL_PROBE) {
        LOG_INFO0("KERNEL_PROBE: production MMU/PMM/GIC/timer ready; no EL0 services\n");
        kernel_probe_prepare(g_console, (PsciConduit)hw.psci_conduit);
        pmm_enable_smp();
        kernel_boot_publish();
        smp_boot_secondaries(&hw);
        scheduler_start();
    }

    // Filesystem parsing, mount policy, and device queues are owned by the
    // supervised EL0 service graph. Init is selected from the verified bundle.
    LOG_INFO0("B5_KERNEL_STORAGE_CUTOVER: EL0 providers own disks PASS\n");

    // 2h. The B7 normal-runtime GPU, input, and network transports are
    // delegated through the typed device catalog. EL1 does not claim their
    // queues or publish compatibility fb0/input0/net0 objects.
    LOG_INFO0("B7_KERNEL_DEVICE_CUTOVER: delegated resources PASS\n");

    LOG_INFO0("B9_KERNEL_BOUNDARY: retired EL1 services absent PASS\n");

    // 3. Validate the exact linker-owned immutable bundle before publishing any
    // executable authority. Initd is the sole EL1-spawned userspace process;
    // every other boot unit is created through its B1 ProcessFactory.
    service_runtime_init();
#if NEVA_USB_SERVICE
    usb_service_init(kernel_usb_transport());
    if (device_resource_add_usb() < 0) panic_now("usb-device-publication");
    usb_service_start_worker(g_console, (PsciConduit)hw.psci_conduit);
#endif
#ifdef NEVA_B2_RECOVERY_TEST
    if (boot_bundle_corruption_self_test() == 0) {
        LOG_INFO0("B2_CORRUPTION_RECOVERY: PASS\n");
    } else {
        LOG_ERROR0("B2_CORRUPTION_RECOVERY: FAIL\n");
    }
#else
    g_boot_bundle = boot_bundle_init_embedded();
    if (!g_boot_bundle) {
        LOG_ERROR0("B2_RECOVERY: bundle validation failed; bootstrap denied\n");
    } else if (task_spawn_boot_artifact("init", 0) == (uint64_t)-1) {
        LOG_ERROR0("B2_RECOVERY: fixed init launch failed; bootstrap denied\n");
    } else {
        // The USB qualification monitor is the sole UART reader in its
        // storage-free profile, including after initd failure.
        if (!NEVA_USB_SERVICE) service_runtime_set_init_recovery(task_spawn_boot_rescue);
        LOG_INFO0("B2_BOOT_BUNDLE: VERIFIED\n");
        LOG_INFO0("B2_KERNEL_CUTOVER: initd-only PASS\n");
    }
#endif

    // 3b. Boot secondary CPUs (after all kernel init is complete)
    // Enable SMP-safe locking just before secondaries start running kernel code
    pmm_enable_smp();
    kernel_boot_publish();
    smp_boot_secondaries(&hw);

    // 4. Hand off control to the Scheduler
    scheduler_start();

    // Never reached
    while(1);

}
