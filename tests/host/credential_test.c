#include "credential.h"
#include "thread.h"

#include <stdio.h>
#include <stdlib.h>

void* kmalloc(size_t size) {
    return calloc(1, size);
}

void kfree(void* pointer) {
    free(pointer);
}

static int expect(int condition, const char* description) {
    if (condition) return 0;
    fprintf(stderr, "FAIL: %s\n", description);
    return 1;
}

int main(void) {
    NevaThread target = { 0 };
    target.id = 42;
    target.uid = target.euid = target.suid = 1000;
    target.gid = target.egid = target.sgid = 1000;
    target.groups[0] = 7;
    target.ngroups = 1;

    int failed = 0;
    NevaObject* token = credential_mint(target.id, 23, 24);
    failed += expect(token != NULL, "mint bound token");
    failed += expect(credential_apply(&target, token) == 0,
                     "target applies token once");
    failed += expect(target.uid == 23 && target.euid == 23 && target.suid == 23,
                     "all user identities transition");
    failed += expect(target.gid == 24 && target.egid == 24 && target.sgid == 24,
                     "all group identities transition");
    failed += expect(target.ngroups == 0, "supplementary groups cleared");
    failed += expect(credential_apply(&target, token) < 0,
                     "consumed token cannot be replayed");
    token->vtable->destroy(token);

    NevaThread wrong_target = { 0 };
    wrong_target.id = 43;
    token = credential_mint(target.id, 0, 0);
    failed += expect(token != NULL, "mint second token");
    failed += expect(credential_apply(&wrong_target, token) < 0,
                     "token cannot cross process boundary");
    token->vtable->destroy(token);

    failed += expect(credential_apply(&target, credential_authority()) < 0,
                     "authority object is not a credential token");

    if (failed == 0) puts("credential_test: PASS");
    return failed == 0 ? 0 : 1;
}
