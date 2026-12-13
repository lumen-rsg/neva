#include "pager_dependency.h"

#include <stdio.h>
#include <stdlib.h>

#include "thread.h"

void* kmalloc(size_t size) {
    return calloc(1, size);
}

void kfree(void* ptr) {
    free(ptr);
}

static int expect(int condition, const char* name) {
    if (condition) return 0;
    printf("FAIL: %s\n", name);
    return 1;
}

int main(void) {
    int failed = 0;
    NevaThread first = { 0 };
    NevaThread second = { 0 };
    NevaThread third = { 0 };
    NevaThread fourth = { 0 };

    failed += expect(pager_dependency_admit(&first, 1, 2)
                         == NEVA_STATUS_OK,
                     "first dependency admitted");
    failed += expect(pager_dependency_admit(&second, 2, 3)
                         == NEVA_STATUS_OK
                     && pager_dependency_admit(&third, 3, 4)
                         == NEVA_STATUS_OK,
                     "acyclic dependency chain admitted");
    failed += expect(pager_dependency_admit(&fourth, 4, 1)
                         == NEVA_STATUS_BAD_STATE,
                     "multi-hop cycle rejected");
    failed += expect(pager_dependency_admit(&fourth, 4, 4)
                         == NEVA_STATUS_BAD_STATE,
                     "direct cycle rejected");
    failed += expect(pager_dependency_admit(&first, 1, 5)
                         == NEVA_STATUS_ALREADY_EXISTS,
                     "one active dependency per servicing thread");

    pager_dependency_release(&second);
    failed += expect(pager_dependency_admit(&fourth, 4, 1)
                         == NEVA_STATUS_OK,
                     "released middle edge breaks the cycle");
    pager_dependency_release(&first);
    pager_dependency_release(&third);
    pager_dependency_release(&fourth);
    pager_dependency_release(&fourth);

    failed += expect(pager_dependency_admit(&first, 9, 10)
                         == NEVA_STATUS_OK,
                     "released owner may register again");
    pager_dependency_release(&first);

    if (failed) return 1;
    puts("pager_dependency_test: PASS");
    return 0;
}
