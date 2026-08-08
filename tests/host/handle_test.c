#include "handle.h"
#include "thread.h"
#include "vfs.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

static int g_fail_allocation;
static int g_destroy_count;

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
    failed += expect(process_handle_resolve(&child, child_handle,
                                            HANDLE_RIGHT_RPC)
                     == &capability_object,
                     "local capability resolves before revocation");

    failed += expect(process_handle_revoke(&parent, parent_handle, child.id) == 0,
                     "targeted revocation succeeds");
    failed += expect(process_handle_resolve(&child, child_handle,
                                            HANDLE_RIGHT_RPC) == NULL,
                     "revoked slot does not fall back to global object");
    failed += expect(handle_resolve(global_handle) == &global_object,
                     "global collision fixture remains live");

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
    failed += expect(received != NEVA_INVALID_HANDLE
                     && process_handle_resolve(&transfer_destination, received,
                                               HANDLE_RIGHT_RPC)
                        == &transfer_object,
                     "transferred capability keeps source RPC right");
    failed += expect(process_handle_resolve(&transfer_destination, received,
                                            HANDLE_RIGHT_READ) == NULL,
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
    failed += expect(process_handle_resolve_rpc(
                         &transfer_source, read_only_file, FILE_RPC_READ,
                         &authorized_rights) == &read_only_file_object
                     && authorized_rights
                        == (HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC),
                     "read-only file capability authorizes read method");
    failed += expect(process_handle_resolve_rpc(
                         &transfer_source, read_only_file, FILE_RPC_WRITE,
                         NULL) == NULL,
                     "read-only file capability rejects write method");
    failed += expect(process_handle_resolve_typed(
                         &transfer_source, read_only_file, HANDLE_RIGHT_READ,
                         NEVA_OBJECT_VFS) == NULL,
                     "typed resolution rejects wrong object family");

    NevaObject replacement_object;
    object_init(&replacement_object, &test_vtable);
    neva_handle_t stale = received;
    failed += expect(process_handle_release(&transfer_destination, received) == 0,
                     "explicit close releases a process handle");
    neva_handle_t replacement = process_handle_register(
        &transfer_destination, &replacement_object, HANDLE_RIGHT_RPC);
    failed += expect(replacement != NEVA_INVALID_HANDLE && replacement != stale,
                     "recycled slot receives a new generation");
    failed += expect(process_handle_resolve(&transfer_destination, stale,
                                            HANDLE_RIGHT_RPC) == NULL,
                     "stale generation cannot resolve recycled slot");
    failed += expect(process_handle_resolve(&transfer_destination, replacement,
                                            HANDLE_RIGHT_RPC)
                     == &replacement_object,
                     "new generation resolves replacement object");
    failed += expect(process_handle_release(&transfer_destination, stale) == -1,
                     "stale generation cannot close replacement object");

    NevaThread clone = { .id = 22 };
    failed += expect(handle_table_init(&clone) == 0
                     && process_handle_clone_all(&clone,
                                                 &transfer_destination) == 0,
                     "fork-style handle clone succeeds");
    failed += expect(process_handle_resolve(&clone, replacement,
                                            HANDLE_RIGHT_RPC)
                     == &replacement_object,
                     "fork-style clone preserves opaque handle generation");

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
