#include "handle.h"
#include "thread.h"
#include "vfs.h"
#include "event.h"
#include "service.h"
#include "shm.h"
#include "system.h"
#include "vm_object.h"
#include "cap/cap_internal.h"

int pmm_frame_acquire(uintptr_t physical_address) {
    return physical_address != 0 ? 0 : -1;
}

int pmm_frame_release(uintptr_t physical_address) {
    return physical_address != 0 ? 0 : -1;
}

uint32_t pmm_frame_refcount(uintptr_t physical_address) {
    return physical_address != 0 ? 1U : 0U;
}

uint32_t pmm_frame_pincount(uintptr_t physical_address) {
    (void)physical_address;
    return 0;
}

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>
#include <stdatomic.h>

static int g_fail_allocation;
static int g_fail_allocation_after;
static int g_destroy_count;
static int g_event_removal_count;
static uint32_t g_event_removal_pid;
static atomic_int g_smp_ready;
static atomic_int g_smp_continue;
static atomic_int g_smp_rpc_count;
static atomic_int g_smp_destroy_count;
static void* g_expected_vm_object;
static int g_vm_object_destroyed;

int copy_to_rpc(const NevaMessage* message, uintptr_t destination,
                const void* source, size_t size) {
    (void)message;
    (void)destination;
    (void)source;
    (void)size;
    return -1;
}

void event_capability_removed(NevaEvent* event, uint32_t holder_pid) {
    (void)event;
    g_event_removal_count++;
    g_event_removal_pid = holder_pid;
}

static void count_destroy(NevaObject* object) {
    (void)object;
    g_destroy_count++;
}

void* kmalloc(size_t size) {
    if (g_fail_allocation_after > 0
        && --g_fail_allocation_after == 0) {
        return NULL;
    }
    if (g_fail_allocation) {
        g_fail_allocation = 0;
        return NULL;
    }
    return calloc(1, size);
}

void kfree(void* pointer) {
    if (pointer == g_expected_vm_object) g_vm_object_destroyed = 1;
    free(pointer);
}

static int expect(int condition, const char* name) {
    if (condition) return 0;
    printf("FAIL: %s\n", name);
    return 1;
}

static int expect_process_object(NevaThread* thread, neva_handle_t handle,
                                 uint32_t rights, NevaObject* expected,
                                 const char* name) {
    NevaObject* acquired = process_handle_acquire(thread, handle, rights, NULL);
    int result = expect(acquired == expected, name);
    object_release(acquired);
    return result;
}

static uint64_t smp_rpc(NevaObject* object, const NevaMessage* message) {
    (void)object;
    (void)message;
    atomic_fetch_add_explicit(&g_smp_rpc_count, 1, memory_order_relaxed);
    return 0;
}

static void smp_destroy(NevaObject* object) {
    (void)object;
    atomic_fetch_add_explicit(&g_smp_destroy_count, 1, memory_order_relaxed);
}

typedef struct {
    NevaThread* thread;
    neva_handle_t handle;
    int acquired;
} SmpAcquireArgs;

static void* smp_acquire_worker(void* opaque) {
    SmpAcquireArgs* args = (SmpAcquireArgs*)opaque;
    NevaObject* object = process_handle_acquire(
        args->thread, args->handle, HANDLE_RIGHT_RPC, NULL);
    args->acquired = object != NULL;
    atomic_store_explicit(&g_smp_ready, 1, memory_order_release);
    while (atomic_load_explicit(&g_smp_continue, memory_order_acquire) == 0) {
    }
    if (object) {
        NevaMessage message = { 0 };
        object->vtable->rpc(object, &message);
        object_release(object);
    }
    return NULL;
}

int main(void) {
    static const INevaObjectVTable test_vtable = { 0 };
    NevaObject global_object;
    NevaObject capability_object;
    NevaObject allocation_failure_object;
    NevaThread parent = { 0 };
    NevaThread child = { 0 };
    int failed = 0;

    object_init(&global_object, &test_vtable);
    object_init(&capability_object, &test_vtable);
    object_init(&allocation_failure_object, &test_vtable);
    parent.id = 10;
    child.id = 11;

    neva_handle_t global_handle = handle_register(&global_object);
    failed += expect(global_handle != NEVA_INVALID_HANDLE,
                     "global fixture registered");
    failed += expect(handle_table_init(&parent) == 0
                     && handle_table_init(&child) == 0,
                     "process tables initialized");

    static const INevaObjectVTable lifetime_vtable = {
        .destroy = count_destroy,
    };
    NevaObject lifetime_object;
    object_init(&lifetime_object, &lifetime_vtable);
    neva_handle_t lifetime_handle = process_handle_register(
        &parent, &lifetime_object, HANDLE_RIGHT_RPC);
    failed += expect(lifetime_handle != NEVA_INVALID_HANDLE
                     && lifetime_object.ref_count == 1,
                     "first handle acquires sole object reference");
    failed += expect(process_handle_release(&parent, lifetime_handle) == 0
                     && lifetime_object.ref_count == 0
                     && g_destroy_count == 1,
                     "last close destroys an unowned object exactly once");

    neva_handle_t parent_handle = process_handle_register(
        &parent, &capability_object, HANDLE_RIGHT_ALL);
    neva_handle_t child_handle = process_handle_register(
        &child, &capability_object, HANDLE_RIGHT_ALL);
    failed += expect(parent_handle != NEVA_INVALID_HANDLE
                     && child_handle == global_handle,
                     "fixture creates a child/global handle collision");
    failed += expect_process_object(&child, child_handle, HANDLE_RIGHT_RPC,
                                    &capability_object,
                                    "local capability resolves before revocation");

    failed += expect(process_handle_revoke(&parent, parent_handle, child.id) == 0,
                     "targeted revocation succeeds");
    failed += expect_process_object(&child, child_handle, HANDLE_RIGHT_RPC, NULL,
                                    "revoked slot does not fall back to global object");
    NevaObject* acquired_global = handle_acquire(global_handle);
    failed += expect(acquired_global == &global_object,
                     "global collision fixture remains live");
    object_release(acquired_global);

    uint32_t old_handle_count = parent.handle_count;
    uint32_t old_ref_count = allocation_failure_object.ref_count;
    g_fail_allocation = 1;
    failed += expect(process_handle_register(&parent,
                                             &allocation_failure_object,
                                             HANDLE_RIGHT_ALL)
                     == NEVA_INVALID_HANDLE,
                     "capability creation fails when tracking allocation fails");
    failed += expect(parent.handle_count == old_handle_count
                     && allocation_failure_object.ref_count == old_ref_count
                     && allocation_failure_object.cap_refs == NULL,
                     "tracking failure leaves handle and object state unchanged");

    NevaThread transfer_source = { .id = 20 };
    NevaThread transfer_destination = { .id = 21 };
    NevaObject transfer_object;
    object_init(&transfer_object, &test_vtable);
    failed += expect(handle_table_init(&transfer_source) == 0
                     && handle_table_init(&transfer_destination) == 0,
                     "transfer process tables initialized");
    neva_handle_t attenuated = process_handle_register(
        &transfer_source, &transfer_object,
        HANDLE_RIGHT_RPC | HANDLE_RIGHT_TRANSFER);
    failed += expect(process_handle_set_flags(&transfer_source, attenuated,
                                              HANDLE_FLAG_CLOEXEC)
                     == NEVA_STATUS_OK,
                     "valid handle flags are accepted without consuming rights");
    uint32_t source_flags = 0;
    failed += expect(process_handle_get_flags(&transfer_source, attenuated,
                                              &source_flags)
                     == NEVA_STATUS_OK
                     && source_flags == HANDLE_FLAG_CLOEXEC,
                     "handle flags round-trip independently of rights");
    failed += expect(process_handle_set_flags(&transfer_source, attenuated,
                                              HANDLE_FLAGS_MASK << 1)
                     == NEVA_STATUS_INVALID_ARGUMENT
                     && process_handle_get_flags(&transfer_source, attenuated,
                                                 &source_flags)
                        == NEVA_STATUS_OK
                     && source_flags == HANDLE_FLAG_CLOEXEC,
                     "unknown handle flags fail without changing the entry");
    neva_handle_t received = process_handle_transfer(
        &transfer_source, &transfer_destination, attenuated, HANDLE_RIGHT_ALL);
    failed += expect(received != NEVA_INVALID_HANDLE,
                     "transferred capability is created");
    failed += expect_process_object(&transfer_destination, received,
                                    HANDLE_RIGHT_RPC, &transfer_object,
                                    "transferred capability keeps source RPC right");
    failed += expect_process_object(&transfer_destination, received,
                                    HANDLE_RIGHT_READ, NULL,
                                    "transferred capability cannot gain source-missing rights");
    uint32_t received_rights = 0;
    failed += expect(process_handle_get_rights(&transfer_destination, received,
                                               &received_rights) == 0
                     && received_rights
                        == (HANDLE_RIGHT_RPC | HANDLE_RIGHT_TRANSFER),
                     "reported transfer rights equal attenuated source rights");
    uint32_t received_flags = UINT32_MAX;
    failed += expect(process_handle_get_flags(&transfer_destination, received,
                                              &received_flags)
                     == NEVA_STATUS_OK && received_flags == 0,
                     "ordinary IPC-style transfer clears local flags");
    neva_handle_t copied = process_handle_copy(
        &transfer_source, attenuated, HANDLE_RIGHT_RPC);
    uint32_t copied_flags = UINT32_MAX;
    failed += expect(copied != NEVA_INVALID_HANDLE
                     && process_handle_get_flags(&transfer_source, copied,
                                                 &copied_flags)
                        == NEVA_STATUS_OK
                     && copied_flags == 0,
                     "duplicate and attenuated handles start with flags clear");

    NevaObject immobile_object;
    object_init(&immobile_object, &test_vtable);
    neva_handle_t immobile = process_handle_register(
        &transfer_source, &immobile_object, HANDLE_RIGHT_RPC);
    failed += expect(process_handle_transfer(
                         &transfer_source, &transfer_destination, immobile,
                         HANDLE_RIGHT_ALL) == NEVA_INVALID_HANDLE,
                     "capability without transfer right cannot be transferred");

    NevaObject read_only_file_object;
    object_init_typed(&read_only_file_object, &test_vtable,
                      NEVA_OBJECT_FILE);
    neva_handle_t read_only_file = process_handle_register(
        &transfer_source, &read_only_file_object,
        HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC);
    uint32_t authorized_rights = 0;
    NevaObject* authorized_file = process_handle_acquire_rpc(
        &transfer_source, read_only_file, FILE_RPC_READ, &authorized_rights);
    failed += expect(authorized_file == &read_only_file_object
                     && authorized_rights == (HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC),
                     "read-only file capability authorizes read method");
    object_release(authorized_file);
    NevaObject* rejected_file = process_handle_acquire_rpc(
        &transfer_source, read_only_file, FILE_RPC_WRITE, NULL);
    failed += expect(rejected_file == NULL,
                     "read-only file capability rejects write method");
    object_release(rejected_file);
    NevaObject pager_object;
    object_init_typed(&pager_object, &test_vtable, NEVA_OBJECT_PAGER);
    neva_handle_t opaque_pager = process_handle_register(
        &transfer_source, &pager_object, HANDLE_RIGHT_RPC);
    neva_handle_t inspect_pager = process_handle_register(
        &transfer_source, &pager_object,
        HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT);
    NevaObject* rejected_stats = process_handle_acquire_rpc(
        &transfer_source, opaque_pager, PAGER_RPC_QUERY_STATS, NULL);
    NevaObject* authorized_stats = process_handle_acquire_rpc(
        &transfer_source, inspect_pager, PAGER_RPC_QUERY_STATS, NULL);
    failed += expect(opaque_pager != NEVA_INVALID_HANDLE
                     && inspect_pager != NEVA_INVALID_HANDLE
                     && rejected_stats == NULL
                     && authorized_stats == &pager_object,
                     "Pager statistics require inspect authority");
    object_release(rejected_stats);
    object_release(authorized_stats);
    NevaObject* wrong_type = process_handle_acquire_typed(
        &transfer_source, read_only_file, HANDLE_RIGHT_READ,
        NEVA_OBJECT_VFS, NULL);
    failed += expect(wrong_type == NULL,
                     "typed resolution rejects wrong object family");
    object_release(wrong_type);

    NevaObject replacement_object;
    object_init(&replacement_object, &test_vtable);
    neva_handle_t stale = received;
    failed += expect(process_handle_release(&transfer_destination, received) == 0,
                     "explicit close releases a process handle");
    neva_handle_t replacement = process_handle_register(
        &transfer_destination, &replacement_object, HANDLE_RIGHT_RPC);
    failed += expect(replacement != NEVA_INVALID_HANDLE && replacement != stale,
                     "recycled slot receives a new generation");
    failed += expect_process_object(&transfer_destination, stale,
                                    HANDLE_RIGHT_RPC, NULL,
                                    "stale generation cannot resolve recycled slot");
    failed += expect_process_object(&transfer_destination, replacement,
                                    HANDLE_RIGHT_RPC, &replacement_object,
                                    "new generation resolves replacement object");
    failed += expect(process_handle_release(&transfer_destination, stale) == -1,
                     "stale generation cannot close replacement object");

    NevaThread clone = { .id = 22 };
    failed += expect(process_handle_set_flags(&transfer_destination,
                                              replacement,
                                              HANDLE_FLAG_CLOEXEC)
                     == NEVA_STATUS_OK
                     && handle_table_init(&clone) == 0
                     && process_handle_clone_all(&clone,
                                                 &transfer_destination) == 0,
                     "fork-style handle clone succeeds");
    failed += expect_process_object(&clone, replacement, HANDLE_RIGHT_RPC,
                                    &replacement_object,
                                    "fork-style clone preserves opaque handle generation");
    uint32_t clone_flags = 0;
    failed += expect(process_handle_get_flags(&clone, replacement,
                                              &clone_flags)
                     == NEVA_STATUS_OK
                     && clone_flags == HANDLE_FLAG_CLOEXEC,
                     "fork-style clone preserves process-local flags");
    process_handle_close_on_exec(&clone);
    failed += expect(process_handle_get_flags(&clone, replacement,
                                              &clone_flags)
                     == NEVA_STATUS_BAD_HANDLE
                     && expect_process_object(&transfer_destination,
                                              replacement, HANDLE_RIGHT_RPC,
                                              &replacement_object,
                                              "parent handle survives child exec")
                        == 0,
                     "forked flags close only the execing child's handle");

    NevaThread exec_process = { .id = 23 };
    NevaObject exec_destroyed;
    NevaObject exec_survivor;
    NevaObject mapped_object;
    NevaObject event_object;
    object_init(&exec_destroyed, &lifetime_vtable);
    object_init(&exec_survivor, &test_vtable);
    object_init(&mapped_object, &lifetime_vtable);
    object_init_typed(&event_object, &lifetime_vtable, NEVA_OBJECT_EVENT);
    failed += expect(handle_table_init(&exec_process) == 0,
                     "exec fixture handle table initialized");
    neva_handle_t exec_closed = process_handle_register(
        &exec_process, &exec_destroyed, HANDLE_RIGHT_READ);
    neva_handle_t exec_kept = process_handle_register(
        &exec_process, &exec_survivor, HANDLE_RIGHT_RPC);
    neva_handle_t mapped_handle = process_handle_register(
        &exec_process, &mapped_object, HANDLE_RIGHT_ALL);
    neva_handle_t event_handle = process_handle_register(
        &exec_process, &event_object, HANDLE_RIGHT_ALL);
    NevaObject* mapping_reference = object_acquire(&mapped_object);
    failed += expect(exec_closed != NEVA_INVALID_HANDLE
                     && exec_kept != NEVA_INVALID_HANDLE
                     && mapped_handle != NEVA_INVALID_HANDLE
                     && event_handle != NEVA_INVALID_HANDLE
                     && mapping_reference == &mapped_object
                     && process_handle_set_flags(&exec_process, exec_closed,
                                                 HANDLE_FLAG_CLOEXEC)
                        == NEVA_STATUS_OK
                     && process_handle_set_flags(&exec_process, mapped_handle,
                                                 HANDLE_FLAG_CLOEXEC)
                        == NEVA_STATUS_OK
                     && process_handle_set_flags(&exec_process, event_handle,
                                                 HANDLE_FLAG_CLOEXEC)
                        == NEVA_STATUS_OK,
                     "exec fixture publishes flagged and retained handles");
    int destroys_before_exec = g_destroy_count;
    process_handle_close_on_exec(&exec_process);
    uint32_t kept_flags = UINT32_MAX;
    failed += expect(process_handle_get_flags(&exec_process, exec_closed, NULL)
                     == NEVA_STATUS_INVALID_ARGUMENT
                     && process_handle_get_flags(&exec_process, exec_closed,
                                                 &source_flags)
                        == NEVA_STATUS_BAD_HANDLE
                     && process_handle_get_flags(&exec_process, exec_kept,
                                                 &kept_flags)
                        == NEVA_STATUS_OK
                     && kept_flags == 0
                     && expect_process_object(&exec_process, exec_kept,
                                              HANDLE_RIGHT_RPC,
                                              &exec_survivor,
                                              "unflagged exec handle preserves rights")
                        == 0,
                     "exec closes only flagged entries and preserves survivors");
    failed += expect(g_destroy_count == destroys_before_exec + 2
                     && mapped_object.ref_count == 1,
                     "last-close destruction runs while mapping references survive");
    failed += expect(g_event_removal_count == 1
                     && g_event_removal_pid == exec_process.id,
                     "exec close reports removed event capability outside lock");
    neva_handle_t exec_replacement = process_handle_register(
        &exec_process, &capability_object, HANDLE_RIGHT_READ);
    uint32_t replacement_flags = UINT32_MAX;
    failed += expect(exec_replacement != NEVA_INVALID_HANDLE
                     && exec_replacement != exec_closed
                     && process_handle_get_flags(&exec_process,
                                                 exec_replacement,
                                                 &replacement_flags)
                        == NEVA_STATUS_OK
                     && replacement_flags == 0
                     && expect_process_object(&exec_process, exec_closed,
                                              HANDLE_RIGHT_READ, NULL,
                                              "exec-stale generation is rejected")
                        == 0,
                     "exec advances generations before slot reuse");
    object_release(mapping_reference);
    failed += expect(g_destroy_count == destroys_before_exec + 3,
                     "mapped object is destroyed after its final mapping reference");
    process_handle_release_all(&exec_process);

    static const INevaObjectVTable smp_vtable = {
        .destroy = smp_destroy,
        .rpc = smp_rpc,
    };
    NevaObject smp_object;
    NevaThread smp_owner = { .id = 30 };
    NevaThread smp_client = { .id = 31 };
    object_init(&smp_object, &smp_vtable);
    failed += expect(handle_table_init(&smp_owner) == 0
                     && handle_table_init(&smp_client) == 0,
                     "SMP process tables initialized");
    neva_handle_t smp_owner_handle = process_handle_register(
        &smp_owner, &smp_object, HANDLE_RIGHT_ALL);
    neva_handle_t smp_client_handle = process_handle_register(
        &smp_client, &smp_object, HANDLE_RIGHT_RPC);
    SmpAcquireArgs smp_args = {
        .thread = &smp_client,
        .handle = smp_client_handle,
    };
    pthread_t worker;
    int worker_result = pthread_create(&worker, NULL, smp_acquire_worker,
                                       &smp_args);
    failed += expect(worker_result == 0,
                     "SMP acquire worker starts");
    if (worker_result == 0) {
        while (atomic_load_explicit(&g_smp_ready, memory_order_acquire) == 0) {
        }
        failed += expect(process_handle_revoke(&smp_owner, smp_owner_handle,
                                               smp_client.id) == 0
                         && process_handle_release(&smp_owner,
                                                   smp_owner_handle) == 0
                         && atomic_load_explicit(&g_smp_destroy_count,
                                                 memory_order_relaxed) == 0,
                         "revocation cannot destroy a concurrently pinned object");
        atomic_store_explicit(&g_smp_continue, 1, memory_order_release);
        failed += expect(pthread_join(worker, NULL) == 0
                         && smp_args.acquired
                         && atomic_load_explicit(&g_smp_rpc_count,
                                                 memory_order_relaxed) == 1
                         && atomic_load_explicit(&g_smp_destroy_count,
                                                 memory_order_relaxed) == 1,
                         "pinned RPC completes before final destruction");
    }
    process_handle_release_all(&smp_client);
    process_handle_release_all(&smp_owner);

    NevaThread spawn_source = { .id = 40 };
    NevaThread spawn_destination = { .id = 41 };
    NevaObject process_object;
    NevaObject domain_object;
    NevaObject copy_object;
    NevaObject move_object;
    object_init_typed(&process_object, &test_vtable, NEVA_OBJECT_PROCESS);
    object_init_typed(&domain_object, &test_vtable,
                      NEVA_OBJECT_SERVICE_DOMAIN);
    object_init(&copy_object, &test_vtable);
    object_init(&move_object, &test_vtable);
    failed += expect(handle_table_init(&spawn_source) == 0
                     && handle_table_init(&spawn_destination) == 0,
                     "spawn transaction tables initialized");
    neva_handle_t copy_source = process_handle_register(
        &spawn_source, &copy_object,
        HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC | HANDLE_RIGHT_TRANSFER);
    neva_handle_t move_source = process_handle_register(
        &spawn_source, &move_object,
        HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC | HANDLE_RIGHT_TRANSFER);
    failed += expect(process_handle_set_flags(&spawn_source, move_source,
                                              HANDLE_FLAG_CLOEXEC)
                         == NEVA_STATUS_OK,
                     "spawn move fixture retains exact local flags");
    NevaObject* copy_pin = process_handle_acquire(
        &spawn_source, copy_source, HANDLE_RIGHT_TRANSFER, NULL);
    NevaObject* move_pin = process_handle_acquire(
        &spawn_source, move_source, HANDLE_RIGHT_TRANSFER, NULL);
    SpawnHandleTransfer spawn_transfers[2] = {
        {
            .source_handle = copy_source,
            .pinned_object = copy_pin,
            .requested_rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC,
        },
        {
            .source_handle = move_source,
            .pinned_object = move_pin,
            .requested_rights = HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC,
            .handle_flags = HANDLE_FLAG_CLOEXEC,
            .move = 1,
        },
    };
    neva_handle_t child_handles[4] = { 0 };
    neva_handle_t caller_process = 0;
    uint32_t source_count_before = spawn_source.handle_count;
    uint32_t copy_refs_before = copy_object.ref_count;
    uint32_t move_refs_before = move_object.ref_count;
    for (int fail_at = 1; fail_at <= 4; fail_at++) {
        caller_process = NEVA_INVALID_HANDLE;
        g_fail_allocation_after = fail_at;
        failed += expect(process_handle_commit_spawn(
                             &spawn_source, &spawn_destination, &process_object,
                             &domain_object, spawn_transfers, 2, child_handles,
                             &caller_process) == NEVA_STATUS_NO_MEMORY,
                         "spawn allocation failure matrix is reported");
        failed += expect(spawn_source.handle_count == source_count_before
                         && spawn_destination.handle_count == 1
                         && copy_object.ref_count == copy_refs_before
                         && move_object.ref_count == move_refs_before
                         && caller_process == NEVA_INVALID_HANDLE
                         && expect_process_object(
                                &spawn_source, copy_source, HANDLE_RIGHT_READ,
                                &copy_object,
                                "failed spawn preserves copy source") == 0
                         && expect_process_object(
                                &spawn_source, move_source, HANDLE_RIGHT_WRITE,
                                &move_object,
                                "failed spawn preserves move source") == 0,
                         "failed spawn leaves tokens, refs, and destination exact");
    }
    failed += expect(process_handle_commit_spawn(
                         &spawn_source, &spawn_destination, &process_object,
                         &domain_object, spawn_transfers, 2, child_handles,
                         &caller_process) == NEVA_STATUS_OK,
                     "spawn capability transaction commits");
    uint32_t moved_flags = 0;
    failed += expect(child_handles[0] == 3 && child_handles[1] == 4
                     && child_handles[2] == 1 && child_handles[3] == 2
                     && caller_process != NEVA_INVALID_HANDLE,
                     "spawn publishes deterministic opaque startup tokens");
    failed += expect_process_object(&spawn_destination, child_handles[2],
                                    HANDLE_RIGHT_READ, &copy_object,
                                    "spawn copy reaches child");
    failed += expect_process_object(&spawn_destination, child_handles[3],
                                    HANDLE_RIGHT_WRITE, &move_object,
                                    "spawn move reaches child");
    failed += expect(expect_process_object(&spawn_source, move_source,
                                           HANDLE_RIGHT_WRITE, NULL,
                                           "committed move consumes exact source")
                         == 0
                     && expect_process_object(&spawn_source, copy_source,
                                              HANDLE_RIGHT_READ, &copy_object,
                                              "committed copy preserves source")
                            == 0
                     && process_handle_get_flags(&spawn_destination,
                                                 child_handles[3],
                                                 &moved_flags)
                            == NEVA_STATUS_OK
                     && moved_flags == HANDLE_FLAG_CLOEXEC,
                     "spawn copy/move and flags commit atomically");
    object_release(copy_pin);
    object_release(move_pin);
    process_handle_release_all(&spawn_destination);
    process_handle_release_all(&spawn_source);

    process_handle_release_all(&child);
    process_handle_release_all(&parent);
    process_handle_release_all(&transfer_destination);
    process_handle_release_all(&transfer_source);
    process_handle_release_all(&clone);
    handle_release(global_handle);

    NevaThread vmo_owner = { 0 };
    failed += expect(handle_table_init(&vmo_owner) == 0,
                     "VMO owner handle table initializes");
    VmObject* vmo = vm_object_create_anonymous(
        USER_PAGE_SIZE, VM_PROT_READ | VM_PROT_WRITE, 0);
    g_expected_vm_object = vmo;
    neva_handle_t vmo_handle = vmo ? process_handle_register(
        &vmo_owner, &vmo->base,
        HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC
            | HANDLE_RIGHT_TRANSFER | HANDLE_RIGHT_INSPECT) : 0;
    failed += expect(vmo_handle != NEVA_INVALID_HANDLE
                     && process_handle_release(&vmo_owner, vmo_handle) == 0
                     && g_vm_object_destroyed,
                     "last VMO handle destroys the object");
    g_expected_vm_object = NULL;
    process_handle_release_all(&vmo_owner);

    NevaObject recycled_global;
    object_init(&recycled_global, &test_vtable);
    for (int i = 0; i < 2 * 1024; i++) {
        neva_handle_t recycled = handle_register(&recycled_global);
        failed += expect(recycled != NEVA_INVALID_HANDLE,
                         "released global handle slots remain reusable");
        if (recycled == NEVA_INVALID_HANDLE) break;
        handle_release(recycled);
    }

    failed += expect(
        cap_rpc_method_rights(NEVA_OBJECT_SYSTEM, SYSTEM_RPC_UPTIME)
            == HANDLE_RIGHT_READ
        && cap_rpc_method_rights(NEVA_OBJECT_SYSTEM, SYSTEM_RPC_SET_COMM)
            == HANDLE_RIGHT_READ
        && cap_rpc_method_rights(NEVA_OBJECT_SYSTEM, SYSTEM_RPC_POWEROFF)
            == HANDLE_RIGHT_ADMIN
        && cap_rpc_method_rights(NEVA_OBJECT_SYSTEM, SYSTEM_RPC_REBOOT)
            == HANDLE_RIGHT_ADMIN,
        "system poweroff/reboot RPCs require ADMIN while queries and SET_COMM require READ");

    {
        NevaThread scaled = { .id = 30 };
        NevaObject scaled_obj;
        neva_handle_t registered[PROCESS_MAX_HANDLES - 1] = { 0 };
        object_init(&scaled_obj, &test_vtable);
        failed += expect(handle_table_init(&scaled) == 0,
                         "scaled 512-slot handle table initializes");
        int alloc_ok = 1;
        for (uint32_t i = 0; i < PROCESS_MAX_HANDLES - 1U; i++) {
            registered[i] = process_handle_register(
                &scaled, &scaled_obj, HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC);
            if (registered[i] == NEVA_INVALID_HANDLE) {
                alloc_ok = 0;
                break;
            }
            if (i < 150U
                && process_handle_set_flags(&scaled, registered[i],
                                            HANDLE_FLAG_CLOEXEC)
                       != NEVA_STATUS_OK) {
                alloc_ok = 0;
                break;
            }
        }
        failed += expect(alloc_ok
                         && process_handle_register(
                                &scaled, &scaled_obj, HANDLE_RIGHT_READ)
                                == NEVA_INVALID_HANDLE,
                         "511 process handle slots fill cleanly then reject overflow");
        process_handle_close_on_exec(&scaled);
        int cloexec_ok = 1;
        for (uint32_t i = 0; i < PROCESS_MAX_HANDLES - 1U; i++) {
            NevaObject* resolved = process_handle_acquire(
                &scaled, registered[i], HANDLE_RIGHT_READ, NULL);
            if (i < 150U) {
                if (resolved != NULL) { cloexec_ok = 0; object_release(resolved); }
            } else {
                if (resolved != &scaled_obj) cloexec_ok = 0;
                object_release(resolved);
            }
        }
        failed += expect(cloexec_ok
                         && scaled_obj.ref_count == (PROCESS_MAX_HANDLES - 1U - 150U),
                         "batched close-on-exec closes >64 CLOEXEC handles and keeps non-CLOEXEC");
        process_handle_release_all(&scaled);
        failed += expect(scaled_obj.ref_count == 0
                         && scaled_obj.cap_refs == NULL,
                         "batched release-all frees remaining >64 handles cleanly");
    }

    {
        NevaThread shm_proc = { .id = 32 };
        NevaObject shm_obj;
        object_init_typed(&shm_obj, &test_vtable, NEVA_OBJECT_SHM);
        failed += expect(handle_table_init(&shm_proc) == 0,
                         "shm query handle table initialized");
        neva_handle_t ro_transfer = process_handle_register(
            &shm_proc, &shm_obj, HANDLE_RIGHT_READ | HANDLE_RIGHT_TRANSFER);
        neva_handle_t wo_only = process_handle_register(
            &shm_proc, &shm_obj, HANDLE_RIGHT_WRITE | HANDLE_RIGHT_TRANSFER);
        uint32_t out_rights = 0;
        NevaObject* got = process_handle_acquire_rpc(
            &shm_proc, ro_transfer, SHM_RPC_QUERY, &out_rights);
        failed += expect(got == &shm_obj
                         && out_rights == (HANDLE_RIGHT_READ | HANDLE_RIGHT_TRANSFER),
                         "SHM_RPC_QUERY succeeds on attenuated READ|TRANSFER SHM without RPC right");
        if (got) object_release(got);
        NevaObject* denied_wo = process_handle_acquire_rpc(
            &shm_proc, wo_only, SHM_RPC_QUERY, NULL);
        failed += expect(denied_wo == NULL,
                         "SHM_RPC_QUERY rejects SHM handle lacking READ right");
        if (denied_wo) object_release(denied_wo);
        NevaObject* denied_unknown = process_handle_acquire_rpc(
            &shm_proc, ro_transfer, 99U, NULL);
        failed += expect(denied_unknown == NULL,
                         "non-query SHM RPC still requires HANDLE_RIGHT_RPC");
        if (denied_unknown) object_release(denied_unknown);
        process_handle_release_all(&shm_proc);
    }

    {
        NevaObject shared_obj;
        object_init(&shared_obj, &test_vtable);

        NevaThread root_proc = { .id = 50, .uid = 0, .euid = 0, .suid = 0 };
        NevaThread alice = { .id = 51, .uid = 1000, .euid = 1000, .suid = 1000 };
        NevaThread alice_peer = { .id = 52, .uid = 1000, .euid = 1000, .suid = 1000 };
        NevaThread bob = { .id = 53, .uid = 1001, .euid = 1001, .suid = 1001 };
        NevaThread alice_sibling = {
            .id = 54,
            .tgid = 51,
            .thread_group_leader = &alice,
            .euid = 0, // Stale sibling copy must never bypass leader euid=1000.
        };

        failed += expect(handle_table_init(&root_proc) == 0
                         && handle_table_init(&alice) == 0
                         && handle_table_init(&alice_peer) == 0
                         && handle_table_init(&bob) == 0,
                         "revoke authorization process tables initialized");

        neva_handle_t root_h = process_handle_register(
            &root_proc, &shared_obj, HANDLE_RIGHT_ALL);
        neva_handle_t alice_h = process_handle_register(
            &alice, &shared_obj, HANDLE_RIGHT_ALL);
        neva_handle_t alice_no_xfer = process_handle_register(
            &alice, &shared_obj, HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC);
        neva_handle_t alice_peer_h = process_handle_register(
            &alice_peer, &shared_obj, HANDLE_RIGHT_ALL);
        neva_handle_t bob_h = process_handle_register(
            &bob, &shared_obj, HANDLE_RIGHT_ALL);

        failed += expect(
            process_handle_revoke(&alice, alice_no_xfer, alice_peer.id) < 0,
            "revoke without TRANSFER right fails");
        failed += expect_process_object(
            &alice_peer, alice_peer_h, HANDLE_RIGHT_RPC, &shared_obj,
            "peer handle survives failed no-transfer revoke");

        failed += expect(
            process_handle_revoke(&alice, alice_h, root_proc.id)
                == NEVA_STATUS_ACCESS_DENIED,
            "unprivileged process cannot targeted-revoke root handle");
        failed += expect_process_object(
            &root_proc, root_h, HANDLE_RIGHT_RPC, &shared_obj,
            "root handle remains live after unauthorized targeted revoke");

        failed += expect(
            process_handle_revoke(&alice, alice_h, bob.id)
                == NEVA_STATUS_ACCESS_DENIED,
            "unprivileged process cannot targeted-revoke cross-UID handle");
        failed += expect_process_object(
            &bob, bob_h, HANDLE_RIGHT_RPC, &shared_obj,
            "cross-UID handle remains live after unauthorized targeted revoke");

        failed += expect(
            process_handle_revoke(&alice_sibling, alice_h, root_proc.id)
                == NEVA_STATUS_ACCESS_DENIED,
            "sibling with stale euid=0 cannot revoke root handle");
        failed += expect_process_object(
            &root_proc, root_h, HANDLE_RIGHT_RPC, &shared_obj,
            "root handle remains live after sibling revoke attempt");

        failed += expect(
            process_handle_revoke(&alice, alice_h, 0U) == 0,
            "unprivileged revoke-all succeeds for authorized peers only");
        failed += expect_process_object(
            &alice_peer, alice_peer_h, HANDLE_RIGHT_RPC, NULL,
            "unprivileged revoke-all revokes same-UID peer handle");
        failed += expect_process_object(
            &root_proc, root_h, HANDLE_RIGHT_RPC, &shared_obj,
            "unprivileged revoke-all never strips root handle");
        failed += expect_process_object(
            &bob, bob_h, HANDLE_RIGHT_RPC, &shared_obj,
            "unprivileged revoke-all never strips cross-UID handle");
        failed += expect_process_object(
            &alice, alice_h, HANDLE_RIGHT_RPC, &shared_obj,
            "caller retains own handle after revoke-all");

        failed += expect(
            process_handle_revoke(&alice, alice_h, 0U) == 0,
            "unprivileged revoke-all with only foreign holders leaves them intact");
        failed += expect_process_object(
            &root_proc, root_h, HANDLE_RIGHT_RPC, &shared_obj,
            "root handle remains intact on second unprivileged revoke-all");
        failed += expect_process_object(
            &bob, bob_h, HANDLE_RIGHT_RPC, &shared_obj,
            "cross-UID handle remains intact on second unprivileged revoke-all");

        alice_peer_h = process_handle_register(
            &alice_peer, &shared_obj, HANDLE_RIGHT_ALL);
        failed += expect(
            process_handle_revoke(&alice, alice_h, alice_peer.id) == 0,
            "unprivileged process can targeted-revoke same-UID peer");
        failed += expect_process_object(
            &alice_peer, alice_peer_h, HANDLE_RIGHT_RPC, NULL,
            "same-UID peer handle is revoked by targeted revoke");

        failed += expect(
            process_handle_revoke(&root_proc, root_h, 0U) == 0,
            "root revoke-all succeeds across all user processes");
        failed += expect_process_object(
            &alice, alice_h, HANDLE_RIGHT_RPC, NULL,
            "root revoke-all revokes alice handle");
        failed += expect_process_object(
            &alice, alice_no_xfer, HANDLE_RIGHT_RPC, NULL,
            "root revoke-all revokes alice secondary handle");
        failed += expect_process_object(
            &bob, bob_h, HANDLE_RIGHT_RPC, NULL,
            "root revoke-all revokes bob handle");
        failed += expect_process_object(
            &root_proc, root_h, HANDLE_RIGHT_RPC, &shared_obj,
            "root retains own handle after revoke-all");

        process_handle_release_all(&bob);
        process_handle_release_all(&alice_peer);
        process_handle_release_all(&alice);
        process_handle_release_all(&root_proc);
        failed += expect(shared_obj.ref_count == 0
                         && shared_obj.cap_refs == NULL,
                         "revoke authorization fixture frees all refs cleanly");
    }

    if (failed != 0) return 1;
    printf("handle_test: PASS\n");
    return 0;
}
