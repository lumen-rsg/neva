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

    // Multithreaded sibling threads must consult the leader's synchronized
    // credentials rather than a stale per-thread euid=0 copy.
    NevaThread alice_sibling = { 0 };
    alice_sibling.id = 6;
    alice_sibling.tgid = alice.id;
    alice_sibling.thread_group_leader = &alice;
    alice_sibling.address_space = &user_space;
    alice_sibling.uid = alice_sibling.euid = alice_sibling.suid = 0;

    NevaThread root_sibling = { 0 };
    root_sibling.id = 7;
    root_sibling.tgid = root.id;
    root_sibling.thread_group_leader = &root;
    root_sibling.address_space = &user_space;
    root_sibling.uid = root_sibling.euid = root_sibling.suid = 1000;

    failed += expect(!process_may_signal(&alice_sibling, &root),
                     "sibling with stale euid=0 cannot signal root");
    failed += expect(!process_may_signal(&alice_sibling, &bob),
                     "sibling with stale euid=0 cannot signal cross-uid");
    failed += expect(process_may_signal(&alice_sibling, &alice),
                     "sibling can signal its own leader");
    failed += expect(process_may_signal(&alice, &alice_sibling),
                     "leader can signal its own sibling");
    failed += expect(process_may_signal(&alice_sibling, &alice_peer),
                     "sibling can signal same-uid peer");
    failed += expect(!process_may_inspect(&alice_sibling, &root),
                     "sibling with stale euid=0 cannot inspect root");
    failed += expect(!process_may_inspect(&alice_sibling, &bob),
                     "sibling with stale euid=0 cannot inspect cross-uid");
    failed += expect(process_may_inspect(&alice_sibling, &alice_peer),
                     "sibling can inspect same-uid peer");
    failed += expect(!process_may_register_name(&alice_sibling, "system.service"),
                     "sibling with stale euid=0 cannot register system name");
    failed += expect(process_may_register_name(&alice_sibling, "user.1000.service"),
                     "sibling can register leader uid namespace");
    failed += expect(process_may_signal(&root_sibling, &bob),
                     "root sibling inherits leader root signal authority");
    failed += expect(process_may_inspect(&root_sibling, &bob),
                     "root sibling inherits leader root inspect authority");

    if (failed == 0) puts("process_authority_test: PASS");
    return failed == 0 ? 0 : 1;
}
