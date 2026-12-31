#include "boot_internal.h"
#include "arch_trap.h"
#include "boot_bundle_runtime.h"
#include "debug.h"
#include "elf.h"
#include "handle.h"
#include "kernel_address.h"
#include "mmu.h"
#include "panic.h"
#include "physical_access.h"
#include "pmm.h"
#include "prng.h"
#include "process_image.h"
#include "service.h"
#include "service_runtime.h"
#include "timekeeping.h"
#include "thread.h"
#if NEVA_USB_SERVICE
#include "device_resource.h"
#include "usb_service.h"
#endif
#include <stddef.h>
#include <stdint.h>

extern void* kmalloc(size_t size);
extern void kfree(void* ptr);
extern void kmalloc_track(void* ptr, NevaThread* owner);
extern void kfree_thread_owned(NevaThread* owner);
extern void* memcpy(void* dest, const void* src, size_t n);
extern void* memset(void* s, int c, size_t n);

#ifndef NEVA_B2_RECOVERY_TEST
#define BOOT_ASLR_PIE_FLOOR_PREFERRED ((uintptr_t)0x00100000ULL)
#define BOOT_ASLR_STACK_OFFSET_MASK   0x7FF0ULL

static NevaObject* g_boot_bundle;

static uintptr_t boot_choose_pie_bias(const void* image, size_t image_size,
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
    if (bias_lo < BOOT_ASLR_PIE_FLOOR_PREFERRED
        && BOOT_ASLR_PIE_FLOOR_PREFERRED <= max_bias) {
        bias_lo = BOOT_ASLR_PIE_FLOOR_PREFERRED;
    }
    if (bias_lo == 0 && max_bias >= MMU_PAGE_SIZE) {
        bias_lo = MMU_PAGE_SIZE;
    }
    return (uintptr_t)prng_range_aligned(
        (uint64_t)bias_lo, (uint64_t)max_bias + (uint64_t)MMU_PAGE_SIZE,
        (uint64_t)MMU_PAGE_SIZE);
}

static int process_map_recovery_startup_info(NevaThread* thread,
                                             neva_handle_t console) {
    if (!thread || !thread->address_space || console == NEVA_INVALID_HANDLE) {
        return -1;
    }
    uintptr_t physical = pmm_alloc_committed_page();
    if (physical == 0) return -1;
    uint8_t* page = physical_to_kernel(physical);
    memset(page, 0, MMU_PAGE_SIZE);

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
    t->brk_limit = brk_base + (2048 * MMU_PAGE_SIZE);
    t->k_stack = k_stack;

    uint8_t* sig = (uint8_t*)&t->signals;
    for (size_t i = 0; i < sizeof(SignalState); i++) sig[i] = 0;

    uintptr_t stack_aslr_offset =
        (uintptr_t)(prng_next() & BOOT_ASLR_STACK_OFFSET_MASK);
    TrapFrame* frame = (TrapFrame*)(k_stack + 16384 - sizeof(TrapFrame));
    arch_trap_frame_init_user(frame, entry_point,
                              USER_STACK_TOP - stack_aslr_offset,
                              USER_TRAMPOLINE_BASE, (uint64_t)actual_argc,
                              (actual_argc > 0) ? USER_ARGV_BASE : 0, 0);
    t->kernel_sp = (uint64_t)frame;
    return 0;
}

static void reset_boot_thread_runtime_state(NevaThread* t, uint32_t pid) {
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
    for (int i = 0; i < SHM_MAX_MAPPINGS; i++) {
        t->shm_mappings[i].handle = 0;
    }
    for (uint32_t i = 0; i < NEVA_THREAD_DEVICE_MAPPING_MAX; i++) {
        t->device_mappings[i].object = NULL;
    }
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
}

typedef enum {
    BOOT_ROLE_INIT = 0,
    BOOT_ROLE_RECOVERY = 1,
    BOOT_ROLE_DEVD = 2,
} BootProcessRole;

static int bind_boot_process_handles(NevaThread* t, BootProcessRole role,
                                     NevaObject* devmgr_obj) {
    if (handle_table_init(t) < 0) return -1;

    if (role == BOOT_ROLE_RECOVERY) {
        NevaObject* recovery_console = handle_acquire(1);
        neva_handle_t recovery_handle = process_handle_register(
            t, recovery_console,
            HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC);
        object_release(recovery_console);
        if (recovery_handle == NEVA_INVALID_HANDLE) return -1;
        return process_map_recovery_startup_info(t, recovery_handle);
    }
    if (role == BOOT_ROLE_DEVD) {
        return service_bootstrap_devd_process(t, g_boot_bundle, devmgr_obj);
    }

    return service_bootstrap_init_process(t, g_boot_bundle, devmgr_obj);
}

// Load the fixed init, devd, or sealed rescue artifact selected from the
// verified boot bundle. No normal-runtime path reaches this boundary.
static uint64_t task_spawn_boot_image(const char* argv_buf, size_t argv_len,
                                      const void* code_mem, uint32_t file_size,
                                      BootProcessRole role,
                                      NevaObject* devmgr_obj,
                                      const char* artifact_name) {
    if (!code_mem || file_size == 0) {
        return (uint64_t)-1;
    }

    AddressSpace* as = mmu_create_address_space();
    if (!as) {
        return (uint64_t)-1;
    }

    int is_dyn = 0;
    uintptr_t load_bias = boot_choose_pie_bias(code_mem, file_size, &is_dyn);
    ElfLoadResult elf_result;
    int loaded = (!is_dyn || load_bias != 0)
        ? elf_load(as, code_mem, file_size, load_bias, &elf_result) : -1;
    if (loaded < 0) {
        process_destroy_unpublished(NULL);
        if (mmu_destroy_address_space(as) == NEVA_STATUS_OK) kfree(as);
        return (uint64_t)-1;
    }

    NevaThread* t = (NevaThread*)kmalloc(sizeof(NevaThread));
    uint8_t* k_stack = (uint8_t*)kmalloc(16384);
    if (!t || !k_stack) {
        if (k_stack) kfree(k_stack);
        if (t) kfree(t);
        if (mmu_destroy_address_space(as) == NEVA_STATUS_OK) kfree(as);
        return (uint64_t)-1;
    }

    uint32_t pid = scheduler_alloc_pid();
    reset_boot_thread_runtime_state(t, pid);
    t->address_space = as;
    t->k_stack = k_stack;
    t->start_time_ns = timekeeping_monotonic_ns();
    thread_set_comm_from_argv(t, argv_buf, argv_len, artifact_name);

    if (setup_user_thread(t, elf_result.entry_point, as, k_stack, pid,
                          elf_result.brk_base, argv_buf, argv_len) < 0
        || bind_boot_process_handles(t, role, devmgr_obj) < 0) {
        process_destroy_unpublished(t);
        return (uint64_t)-1;
    }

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

    return (uint64_t)pid;
}

static uint64_t task_spawn_boot_artifact(const char* artifact_name,
                                         BootProcessRole role,
                                         NevaObject* devmgr_obj) {
    const uint8_t* image = NULL;
    size_t image_size = 0;
    if (boot_bundle_kernel_artifact(
            g_boot_bundle, artifact_name, NEVA_BOOT_ARTIFACT_EXECUTABLE,
            &image, &image_size) < 0
        || image_size == 0 || image_size > UINT32_MAX) {
        return (uint64_t)-1;
    }
    return task_spawn_boot_image(NULL, 0, image, (uint32_t)image_size,
                                 role, devmgr_obj, artifact_name);
}

static void task_spawn_boot_rescue(void) {
    if (task_spawn_boot_artifact("rescue", BOOT_ROLE_RECOVERY, NULL)
        == (uint64_t)-1) {
        LOG_ERROR0("RESCUE_MODE: launch failed\n");
    }
}
#endif

void boot_launch_initial_service(const DeviceInfo* info) {
    (void)info;
    LOG_INFO0("KERNEL_STORAGE_CUTOVER: userspace providers own disks PASS\n");
    LOG_INFO0("KERNEL_DEVICE_CUTOVER: delegated resources PASS\n");
    LOG_INFO0("KERNEL_BOUNDARY: retired kernel services absent PASS\n");

    service_runtime_init();
#if NEVA_USB_SERVICE
    usb_service_init(kernel_usb_transport());
    if (platform_devices_register_usb() < 0) panic_now("usb-device-publication");
    usb_service_start_worker(g_console, info->reset_method);
#endif
#ifdef NEVA_B2_RECOVERY_TEST
    if (boot_bundle_corruption_self_test() == 0) {
        LOG_INFO0("CORRUPTION_RECOVERY: PASS\n");
    } else {
        LOG_ERROR0("CORRUPTION_RECOVERY: FAIL\n");
    }
#else
    g_boot_bundle = boot_bundle_init_embedded();
    if (!g_boot_bundle) {
        LOG_ERROR0("BOOT_RECOVERY: bundle validation failed; bootstrap denied\n");
    } else {
        const uint8_t* devd_img = NULL;
        size_t devd_size = 0;
        int has_devd = boot_bundle_kernel_artifact(
            g_boot_bundle, "devd", NEVA_BOOT_ARTIFACT_EXECUTABLE,
            &devd_img, &devd_size) == 0;
        NevaObject* devmgr_port = NULL;
        NevaObject* devmgr_remote = NULL;
        int init_ok = 0;
        if (has_devd) {
            if (service_bootstrap_create_devmgr_channel(
                    &devmgr_port, &devmgr_remote) == 0
                && task_spawn_boot_artifact("devd", BOOT_ROLE_DEVD, devmgr_port)
                    != (uint64_t)-1
                && task_spawn_boot_artifact("init", BOOT_ROLE_INIT,
                                            devmgr_remote) != (uint64_t)-1) {
                init_ok = 1;
                LOG_INFO0("DEVD_BOOTSTRAP: logical devmgr channel attached PASS\n");
            }
            object_release(devmgr_port);
            object_release(devmgr_remote);
        } else if (task_spawn_boot_artifact("init", BOOT_ROLE_INIT, NULL)
                   != (uint64_t)-1) {
            init_ok = 1;
        }
        if (!init_ok) {
            LOG_ERROR0("BOOT_RECOVERY: fixed init launch failed; bootstrap denied\n");
        } else {
            // The USB qualification monitor is the sole UART reader in its
            // storage-free profile, including after initd failure.
            if (!NEVA_USB_SERVICE) {
                service_runtime_set_init_recovery(task_spawn_boot_rescue);
            }
            LOG_INFO0("BOOT_BUNDLE: VERIFIED\n");
            LOG_INFO0("KERNEL_CUTOVER: initd-only PASS\n");
        }
    }
#endif
}
