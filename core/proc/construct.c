#include "process_image.h"
#include "arch_trap.h"
#include "debug.h"
#include "elf.h"
#include "handle.h"
#include "kernel_address.h"
#include "prng.h"
#include "thread.h"
#include "timekeeping.h"
#include <stddef.h>
#include <stdint.h>

extern void* kmalloc(size_t size);
extern void kfree(void* ptr);
extern void kmalloc_track(void* ptr, NevaThread* owner);
extern void kfree_thread_owned(NevaThread* owner);

static void destroy_unpublished_resources(NevaThread* thread,
                                          uint8_t* kernel_stack,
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
    destroy_unpublished_resources(thread, (uint8_t*)thread->k_stack,
                                  thread->address_space);
}

static void init_thread_credentials(NevaThread* thread,
                                    const NevaThread* creator) {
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
}

#define CONSTRUCT_ASLR_PIE_FLOOR_PREFERRED ((uintptr_t)0x00100000ULL)
#define CONSTRUCT_ASLR_STACK_OFFSET_MASK   0x7FF0ULL

static uintptr_t construct_choose_pie_bias(const void* image,
                                           size_t image_size,
                                           int* is_dyn_out) {
    *is_dyn_out = 0;
    if (!image || image_size < sizeof(ElfNative_Ehdr)) return 0;
    ElfNative_Ehdr hdr;
    __builtin_memcpy(&hdr, image, sizeof(hdr));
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
        || hdr.e_phoff > image_size
        || (size_t)hdr.e_phnum
               > (image_size - (size_t)hdr.e_phoff)
                     / sizeof(ElfNative_Phdr)) {
        return 0;
    }

    const uint8_t* raw = (const uint8_t*)image;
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
    if (!have_load || max_page_end > USER_IMAGE_LIMIT) return 0;

    uintptr_t min_bias = 0;
    if (min_vaddr < USER_CODE_BASE) {
        uintptr_t delta = USER_CODE_BASE - min_vaddr;
        min_bias = (delta + (MMU_PAGE_SIZE - 1U))
            & ~((uintptr_t)MMU_PAGE_SIZE - 1U);
    }
    uintptr_t max_bias = (USER_IMAGE_LIMIT - max_page_end)
        & ~((uintptr_t)MMU_PAGE_SIZE - 1U);
    if (min_bias > max_bias) return 0;

    uintptr_t bias_lo = min_bias;
    if (bias_lo < CONSTRUCT_ASLR_PIE_FLOOR_PREFERRED
        && CONSTRUCT_ASLR_PIE_FLOOR_PREFERRED <= max_bias) {
        bias_lo = CONSTRUCT_ASLR_PIE_FLOOR_PREFERRED;
    }
    if (bias_lo == 0 && max_bias >= MMU_PAGE_SIZE) {
        bias_lo = MMU_PAGE_SIZE;
    }
    return (uintptr_t)prng_range_aligned(
        (uint64_t)bias_lo, (uint64_t)max_bias + (uint64_t)MMU_PAGE_SIZE,
        (uint64_t)MMU_PAGE_SIZE);
}

static void init_capability_thread_state(NevaThread* thread, uint32_t pid,
                                         AddressSpace* as,
                                         uint8_t* kernel_stack,
                                         const ElfLoadResult* elf_result,
                                         int argc, const NevaThread* creator) {
    object_init(&thread->base, NULL);
    thread->id = pid;
    thread->parent_pid = 0;
    thread->address_space = as;
    thread->brk_floor = elf_result->brk_base;
    thread->brk_base = elf_result->brk_base;
    thread->brk_limit = elf_result->brk_base + 2048 * MMU_PAGE_SIZE;
    thread->k_stack = kernel_stack;
    thread->priority = THREAD_PRIORITY_LOW;
    thread->ipc_wait_slot = 0xFF;
    thread->wait.reason = BLOCK_REASON_NONE;
    init_thread_credentials(thread, creator);
    for (int i = 0; i < SHM_MAX_MAPPINGS; i++) {
        thread->shm_mappings[i].handle = 0;
    }

    uintptr_t stack_aslr_offset =
        (uintptr_t)(prng_next() & CONSTRUCT_ASLR_STACK_OFFSET_MASK);
    TrapFrame* frame = (TrapFrame*)(kernel_stack + 16384 - sizeof(TrapFrame));
    arch_trap_frame_init_user(frame, elf_result->entry_point,
                              USER_STACK_TOP - stack_aslr_offset,
                              USER_TRAMPOLINE_BASE, (uint64_t)argc,
                              argc > 0 ? USER_ARGV_BASE : 0, 0);
    thread->kernel_sp = (uint64_t)frame;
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

    int is_dyn = 0;
    uintptr_t load_bias = construct_choose_pie_bias(image, image_size, &is_dyn);
    ElfLoadResult elf_result;
    int load_status = (!is_dyn || load_bias != 0)
        ? elf_load(as, image, image_size, load_bias, &elf_result) : -1;
    if (load_status < 0) {
        destroy_unpublished_resources(NULL, NULL, as);
        return NEVA_STATUS_INVALID_ARGUMENT;
    }

    NevaThread* thread = (NevaThread*)kmalloc(sizeof(NevaThread));
    uint8_t* kernel_stack = (uint8_t*)kmalloc(16384);
    if (!thread || !kernel_stack) {
        destroy_unpublished_resources(thread, kernel_stack, as);
        return NEVA_STATUS_NO_MEMORY;
    }

    uint32_t pid = scheduler_alloc_pid();
    int actual_argc = 0;
    if (process_setup_user_address_space_vector(
            as, argument_bytes, argument_length, argument_count,
            &actual_argc) < 0) {
        destroy_unpublished_resources(thread, kernel_stack, as);
        return NEVA_STATUS_INVALID_ARGUMENT;
    }

    init_capability_thread_state(thread, pid, as, kernel_stack, &elf_result,
                                 actual_argc, creator);
    thread->start_time_ns = timekeeping_monotonic_ns();
    thread_set_comm_from_argv(thread, (const char*)argument_bytes,
                              argument_length, "process");

    if (handle_table_init(thread) < 0) {
        destroy_unpublished_resources(thread, kernel_stack, as);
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
    kmalloc_track(thread, thread);
    kmalloc_track(thread->k_stack, thread);
    if (scheduler_add_reserved_thread(thread, start_suspended) < 0) {
        // This indicates an internal reservation-accounting violation. Keep the
        // failure closed even though the public path should make it unreachable.
        process_handle_release_all(thread);
        if (mmu_destroy_address_space(thread->address_space) == NEVA_STATUS_OK) {
            kfree(thread->address_space);
        }
        kfree_thread_owned(thread);
        return NEVA_STATUS_BAD_STATE;
    }
    return NEVA_STATUS_OK;
}
