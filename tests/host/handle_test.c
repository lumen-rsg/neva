#include "handle.h"
#include "thread.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

void* kmalloc(size_t size) {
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
    NevaThread parent = { 0 };
    NevaThread child = { 0 };
    int failed = 0;

    object_init(&global_object, &test_vtable);
    object_init(&capability_object, &test_vtable);
    parent.id = 10;
    child.id = 11;

    neva_handle_t global_handle = handle_register(&global_object);
    failed += expect(global_handle != NEVA_INVALID_HANDLE,
                     "global fixture registered");
    failed += expect(handle_table_init(&parent) == 0
                     && handle_table_init(&child) == 0,
                     "process tables initialized");

    neva_handle_t parent_handle = process_handle_register(
        &parent, &capability_object, HANDLE_RIGHT_ALL);
    neva_handle_t child_handle = process_handle_register(
        &child, &capability_object, HANDLE_RIGHT_ALL);
    failed += expect(parent_handle == global_handle && child_handle == global_handle,
                     "fixture creates colliding local and global slots");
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

    process_handle_release_all(&child);
    process_handle_release_all(&parent);
    handle_release(global_handle);

    if (failed != 0) return 1;
    printf("handle_test: PASS\n");
    return 0;
}
