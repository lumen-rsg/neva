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

    uintptr_t stack_aslr_offset = (uintptr_t)(prng_next() & 0xFF0ULL);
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

    uintptr_t load_bias = 0;
    if (image_size >= 18U) {
        const uint8_t* b = (const uint8_t*)image;
        if (b[0] == ELFMAG0 && b[1] == ELFMAG1 && b[2] == ELFMAG2
            && b[3] == ELFMAG3) {
            uint16_t e_type =
                (uint16_t)b[16] | (uint16_t)((uint16_t)b[17] << 8);
            if (e_type == ET_DYN) {
                load_bias = (uintptr_t)prng_range_aligned(
                    USER_ET_DYN_BASE, USER_ET_DYN_BASE + 0x00400000ULL,
                    MMU_PAGE_SIZE);
            }
        }
    }
    ElfLoadResult elf_result;
    int load_status = elf_load(as, image, image_size, load_bias, &elf_result);
    if (load_status < 0 && load_bias != 0) {
        load_status = elf_load(as, image, image_size, 0, &elf_result);
    }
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
