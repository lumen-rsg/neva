#include "process_authority.h"
#include "thread.h"

#include <stdio.h>

static int expect(int condition, const char* description) {
    if (condition) return 0;
    fprintf(stderr, "FAIL: %s\n", description);
    return 1;
}

int main(void) {
    NevaThread root = { 0 };
    NevaThread alice = { 0 };
    NevaThread alice_peer = { 0 };
    NevaThread bob = { 0 };
    AddressSpace user_space = {0};
    root.address_space = alice.address_space = alice_peer.address_space = bob.address_space = &user_space;
    NevaThread worker = {.id = 5};
    root.id = 1;
    root.euid = 0;
    alice.id = 2;
    alice.uid = alice.euid = alice.suid = 1000;
    alice_peer.id = 3;
    alice_peer.uid = alice_peer.euid = alice_peer.suid = 1000;
    bob.id = 4;
    bob.uid = bob.euid = bob.suid = 1001;

    int failed = 0;
    failed += expect(!process_may_signal(&root, &worker), "root cannot signal kernel worker");
    worker.uid = worker.euid = worker.suid = alice.euid;
    failed += expect(!process_may_signal(&alice, &worker), "matching uid cannot signal kernel worker");
    failed += expect(process_may_signal(&root, &bob), "root signal authority");
    failed += expect(process_may_signal(&alice, &alice_peer), "same uid signal");
    failed += expect(process_may_signal(&alice, &alice), "self signal");
    failed += expect(!process_may_signal(&alice, &bob), "cross uid signal denied");
    failed += expect(process_may_inspect(&root, &bob), "root inspection");
    failed += expect(process_may_inspect(&alice, &alice_peer), "same uid inspection");
    failed += expect(!process_may_inspect(&alice, &bob), "cross uid inspection denied");
    failed += expect(process_may_register_name(&root, "system.service"),
                     "root service namespace");
    failed += expect(process_may_register_name(&alice, "user.1000.service"),
                     "own user namespace");
    failed += expect(!process_may_register_name(&alice, "user.1001.service"),
                     "foreign user namespace denied");
    failed += expect(!process_may_register_name(&alice, "system"),
                     "system namespace denied");

    if (failed == 0) puts("process_authority_test: PASS");
    return failed == 0 ? 0 : 1;
}
