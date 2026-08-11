#include "handle.h"
#include "thread.h"
#include "vfs.h"
#include "event.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>
#include <stdatomic.h>

static int g_fail_allocation;
static int g_destroy_count;
static atomic_int g_smp_ready;
static atomic_int g_smp_continue;
static atomic_int g_smp_rpc_count;
static atomic_int g_smp_destroy_count;

void event_capability_removed(NevaEvent* event, uint32_t holder_pid) {
    (void)event;
    (void)holder_pid;
}

static void count_destroy(NevaObject* object) {
    (void)object;
    g_destroy_count++;
}

void* kmalloc(size_t size) {
    if (g_fail_allocation) {
        g_fail_allocation = 0;
        return NULL;
    }
    return malloc(size);
}

void kfree(void* pointer) {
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
    failed += expect(handle_table_init(&clone) == 0
                     && process_handle_clone_all(&clone,
                                                 &transfer_destination) == 0,
                     "fork-style handle clone succeeds");
    failed += expect_process_object(&clone, replacement, HANDLE_RIGHT_RPC,
                                    &replacement_object,
                                    "fork-style clone preserves opaque handle generation");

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

    process_handle_release_all(&child);
    process_handle_release_all(&parent);
    process_handle_release_all(&transfer_destination);
    process_handle_release_all(&transfer_source);
    process_handle_release_all(&clone);
    handle_release(global_handle);

    NevaObject recycled_global;
    object_init(&recycled_global, &test_vtable);
    for (int i = 0; i < 2 * 1024; i++) {
        neva_handle_t recycled = handle_register(&recycled_global);
        failed += expect(recycled != NEVA_INVALID_HANDLE,
                         "released global handle slots remain reusable");
        if (recycled == NEVA_INVALID_HANDLE) break;
        handle_release(recycled);
    }

    if (failed != 0) return 1;
    printf("handle_test: PASS\n");
    return 0;
}
