//
// apps/libc/benchmark.c — Item C VM/event/pager/TTY benchmark
//

#include "libneva.h"
#include "filesystem_service.h"

static uint32_t c9_open_exec_vmo(uint32_t root) {
    static const char path[] = "/bin/true";
    _Alignas(8) uint8_t payload[sizeof(NevaFsResolveV1) + sizeof(path) - 1U] = { 0 };
    NevaFsResolveV1* request = (NevaFsResolveV1*)payload;
    *request = (NevaFsResolveV1){
        .magic = NEVA_RESOLVE_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(*request),
        .path_offset = sizeof(*request),
        .path_length = sizeof(path) - 1U,
        .requested_rights = HANDLE_RIGHT_READ_DATA
            | HANDLE_RIGHT_METADATA_READ | HANDLE_RIGHT_EXECUTE_MAP,
        .expected_namespace_generation = 1,
    };
    memcpy(payload + sizeof(*request), path, sizeof(path) - 1U);
    NevaServiceResult file = sys_service_call(
        root, NAMESPACE_RPC_RESOLVE, (uint64_t)(uintptr_t)payload,
        0, 0, sizeof(payload), NEVA_DEADLINE_INFINITE);
    NevaServiceResult pager = file.handle ? sys_service_call(
        file.handle, REMOTE_FILE_RPC_OPEN_PAGER,
        0, 0, 0, 0, NEVA_DEADLINE_INFINITE)
        : (NevaServiceResult){ .status = file.status };
    NevaServiceResult vmo = pager.handle ? sys_service_call(
        pager.handle, PAGER_FILE_RPC_CREATE_VM_OBJECT,
        0, 0, 0, 0, NEVA_DEADLINE_INFINITE)
        : (NevaServiceResult){ .status = pager.status };
    if (pager.handle) (void)sys_handle_close(pager.handle);
    if (file.handle) (void)sys_handle_close(file.handle);
    return vmo.status == NEVA_STATUS_OK ? vmo.handle : NEVA_INVALID_HANDLE;
}

int neva_item_c_benchmark(uint32_t root) {
    enum { pages = 8, event_rounds = 32, tty_bytes = 32 };
    NevaStartupHandleV1 system_record;
    if (neva_startup_find("system", &system_record) != NEVA_STATUS_OK) return -1;
    uint32_t system = system_record.handle;
    NevaItemCDiagnosticsV1 before = { 0 };
    if ((NevaStatus)(int64_t)sys_rpc(
            system, SYSTEM_RPC_ITEM_C_DIAGNOSTICS,
            (uint64_t)(uintptr_t)&before, sizeof(before)) != NEVA_STATUS_OK
        || before.magic != NEVA_ITEM_C_DIAGNOSTICS_MAGIC) {
        return -1;
    }
    uint8_t* source = (uint8_t*)sys_mmap(
        NULL, pages * USER_PAGE_SIZE, VM_PROT_READ | VM_PROT_WRITE,
        VM_MAP_PRIVATE | VM_MAP_ANONYMOUS | VM_MAP_INHERIT, 0, 0);
    uint8_t* destination = (uint8_t*)sys_mmap(
        NULL, pages * USER_PAGE_SIZE, VM_PROT_READ | VM_PROT_WRITE,
        VM_MAP_PRIVATE | VM_MAP_ANONYMOUS | VM_MAP_INHERIT, 0, 0);
    if (source == (uint8_t*)NEVA_MAP_FAILED
        || destination == (uint8_t*)NEVA_MAP_FAILED) {
        if (source != (uint8_t*)NEVA_MAP_FAILED) {
            (void)sys_munmap(source, pages * USER_PAGE_SIZE);
        }
        if (destination != (uint8_t*)NEVA_MAP_FAILED) {
            (void)sys_munmap(destination, pages * USER_PAGE_SIZE);
        }
        return -1;
    }

    uint64_t start = sys_rpc(system, SYSTEM_RPC_COUNTER_TICKS, 0, 0);
    for (uint32_t page = 0; page < pages; page++) {
        source[page * USER_PAGE_SIZE] = (uint8_t)(page + 1U);
    }
    uint64_t first_touch = sys_rpc(
        system, SYSTEM_RPC_COUNTER_TICKS, 0, 0) - start;
    start = sys_rpc(system, SYSTEM_RPC_COUNTER_TICKS, 0, 0);
    for (uint32_t page = 0; page < pages; page++) {
        memcpy(destination + page * USER_PAGE_SIZE,
               source + page * USER_PAGE_SIZE, USER_PAGE_SIZE);
    }
    uint64_t eager_copy = sys_rpc(
        system, SYSTEM_RPC_COUNTER_TICKS, 0, 0) - start;
    start = sys_rpc(system, SYSTEM_RPC_COUNTER_TICKS, 0, 0);
    int64_t child = sys_fork();
    if (child == 0) {
        for (uint32_t page = 0; page < pages; page++) {
            source[page * USER_PAGE_SIZE] ^= 0x5AU;
        }
        sys_exit(0);
    }
    int child_status = child > 0 ? sys_wait((uint32_t)child) : -1;
    uint64_t cow = sys_rpc(system, SYSTEM_RPC_COUNTER_TICKS, 0, 0) - start;

    int64_t created = sys_event_create(0, 1);
    uint32_t event = created > 0 && created <= UINT32_MAX
        ? (uint32_t)created : NEVA_INVALID_HANDLE;
    start = sys_rpc(system, SYSTEM_RPC_COUNTER_TICKS, 0, 0);
    int event_ok = event != NEVA_INVALID_HANDLE;
    for (uint32_t round = 0; event_ok && round < event_rounds; round++) {
        event_ok = sys_event_signal(event, 1) == NEVA_STATUS_OK
            && sys_event_wait(event, NEVA_DEADLINE_INFINITE, 0)
                == NEVA_STATUS_OK;
    }
    uint64_t event_ticks = sys_rpc(
        system, SYSTEM_RPC_COUNTER_TICKS, 0, 0) - start;
    if (event) (void)sys_handle_close(event);

    uint32_t pager_vmo = c9_open_exec_vmo(root);
    NevaVmObjectInfoV1 pager_info = { 0 };
    NevaStatus pager_query = pager_vmo ? (NevaStatus)(int64_t)sys_rpc(
        pager_vmo, VM_OBJECT_RPC_QUERY,
        (uint64_t)(uintptr_t)&pager_info, sizeof(pager_info))
        : NEVA_STATUS_BAD_HANDLE;
    // The executable probe earlier in the boot touches the header and entry
    // pages. The bounded two-page cache therefore cannot retain this tail page.
    uint64_t pager_offset = 5U * USER_PAGE_SIZE;
    int pager_shape_ok = pager_query == NEVA_STATUS_OK
        && pager_info.size_bytes >= pager_offset + USER_PAGE_SIZE;
    start = sys_rpc(system, SYSTEM_RPC_COUNTER_TICKS, 0, 0);
    int64_t pager_miss_map = pager_shape_ok ? sys_mmap_raw(
        NULL, USER_PAGE_SIZE, VM_PROT_READ,
        VM_MAP_PRIVATE | VM_MAP_DONTFORK, pager_vmo, pager_offset)
        : NEVA_STATUS_BAD_HANDLE;
    if (pager_miss_map >= (int64_t)USER_MMAP_BASE) {
        (void)*(const volatile uint8_t*)(uintptr_t)pager_miss_map;
    }
    uint64_t pager_miss_ticks = sys_rpc(
        system, SYSTEM_RPC_COUNTER_TICKS, 0, 0) - start;
    start = sys_rpc(system, SYSTEM_RPC_COUNTER_TICKS, 0, 0);
    int64_t pager_hit_map = pager_shape_ok ? sys_mmap_raw(
        NULL, USER_PAGE_SIZE, VM_PROT_READ,
        VM_MAP_PRIVATE | VM_MAP_DONTFORK, pager_vmo, pager_offset)
        : NEVA_STATUS_BAD_HANDLE;
    if (pager_hit_map >= (int64_t)USER_MMAP_BASE) {
        (void)*(const volatile uint8_t*)(uintptr_t)pager_hit_map;
    }
    uint64_t pager_hit_ticks = sys_rpc(
        system, SYSTEM_RPC_COUNTER_TICKS, 0, 0) - start;
    if (pager_vmo) (void)sys_handle_close(pager_vmo);
    int pager_ok = pager_miss_map >= (int64_t)USER_MMAP_BASE
        && pager_hit_map >= (int64_t)USER_MMAP_BASE;
    if (pager_miss_map >= (int64_t)USER_MMAP_BASE) {
        (void)sys_munmap((void*)(uintptr_t)pager_miss_map, USER_PAGE_SIZE);
    }
    if (pager_hit_map >= (int64_t)USER_MMAP_BASE) {
        (void)sys_munmap((void*)(uintptr_t)pager_hit_map, USER_PAGE_SIZE);
    }

    start = sys_rpc(system, SYSTEM_RPC_COUNTER_TICKS, 0, 0);
    for (uint32_t index = 0; index < tty_bytes; index++) neva_putc('.');
    neva_putc('\n');
    uint64_t tty_ticks = sys_rpc(
        system, SYSTEM_RPC_COUNTER_TICKS, 0, 0) - start;

    NevaItemCDiagnosticsV1 after = { 0 };
    int diagnostics_ok = (NevaStatus)(int64_t)sys_rpc(
            system, SYSTEM_RPC_ITEM_C_DIAGNOSTICS,
            (uint64_t)(uintptr_t)&after, sizeof(after)) == NEVA_STATUS_OK
        && after.magic == NEVA_ITEM_C_DIAGNOSTICS_MAGIC
        && after.version == NEVA_ITEM_C_DIAGNOSTICS_VERSION
        && after.minor_faults >= before.minor_faults + pages * 2U
        && after.cow_faults >= before.cow_faults + pages
        && after.pager_faults >= before.pager_faults + 2U
        && after.pager_cache_misses >= before.pager_cache_misses + 1U
        && after.pager_cache_hits >= before.pager_cache_hits + 1U;
    (void)sys_munmap(source, pages * USER_PAGE_SIZE);
    (void)sys_munmap(destination, pages * USER_PAGE_SIZE);

    neva_print("BENCH_BASELINE: qemu_relative=1 pages=8 first_touch_ticks=");
    neva_print_int(first_touch);
    neva_print(" eager_copy_ticks=");
    neva_print_int(eager_copy);
    neva_print(" cow_write_wait_ticks=");
    neva_print_int(cow);
    neva_print(" event_roundtrip_ticks=");
    neva_print_int(event_ticks);
    neva_print(" pager_miss_ticks=");
    neva_print_int(pager_miss_ticks);
    neva_print(" pager_hit_ticks=");
    neva_print_int(pager_hit_ticks);
    neva_print(" tty_32b_ticks=");
    neva_print_int(tty_ticks);
    neva_println("");
    neva_print("VM_DIAGNOSTICS: minor/cow/pager/cache-hit/miss/evict/quota=");
    neva_print_int(after.minor_faults);
    neva_print("/"); neva_print_int(after.cow_faults);
    neva_print("/"); neva_print_int(after.pager_faults);
    neva_print("/"); neva_print_int(after.pager_cache_hits);
    neva_print("/"); neva_print_int(after.pager_cache_misses);
    neva_print("/"); neva_print_int(after.pager_cache_evictions);
    neva_print("/"); neva_print_int(after.quota_rejects);
    neva_println("");
    if (!pager_ok || !diagnostics_ok) {
        neva_print("PAGER_DETAIL: root/vmo/query/size/maps=");
        neva_print_int(root);
        neva_print("/"); neva_print_int(pager_vmo);
        neva_print("/"); neva_print_int((uint64_t)(int64_t)pager_query);
        neva_print("/"); neva_print_int(pager_info.size_bytes);
        neva_print("/"); neva_print_int((uint64_t)pager_miss_map);
        neva_print("/"); neva_print_int((uint64_t)pager_hit_map);
        neva_print(" before_pager/hit/miss=");
        neva_print_int(before.pager_faults);
        neva_print("/"); neva_print_int(before.pager_cache_hits);
        neva_print("/"); neva_print_int(before.pager_cache_misses);
        neva_println("");
    }
    if (child_status != 0 || !event_ok || !pager_ok || !diagnostics_ok) return -1;
    neva_println("VM_DIAGNOSTICS: versioned pointer-free counters PASS");
    neva_println("BENCH_BASELINE: QEMU-relative VM/event/TTY baseline PASS");
    return 0;
}
