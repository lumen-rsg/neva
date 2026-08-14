#include "pager_object.h"

#include <stdio.h>
#include <stdlib.h>

static int port_destroyed;

void* kmalloc(size_t size) {
    return calloc(1, size);
}

void kfree(void* pointer) {
    free(pointer);
}

NevaObject* object_acquire(NevaObject* object) {
    if (object) object->ref_count++;
    return object;
}

void object_release(NevaObject* object) {
    if (!object || object->ref_count == 0) return;
    object->ref_count--;
    if (object->ref_count == 0 && object->vtable
        && object->vtable->destroy) {
        object->vtable->destroy(object);
    }
}

int copy_to_rpc(const NevaMessage* message, uintptr_t destination,
                const void* source, size_t size) {
    (void)message;
    (void)destination;
    (void)source;
    (void)size;
    return -1;
}

static void fake_port_destroy(NevaObject* object) {
    (void)object;
    port_destroyed++;
}

static const INevaObjectVTable fake_port_vtable = {
    .destroy = fake_port_destroy,
};

static int expect(int condition, const char* name) {
    if (condition) return 0;
    printf("FAIL: %s\n", name);
    return 1;
}

int main(void) {
    int failed = 0;
    failed += expect(pager_object_validate_create(0, 0)
                     == NEVA_STATUS_INVALID_ARGUMENT,
                     "zero cache limit rejected");
    failed += expect(pager_object_validate_create(
                         NEVA_PAGER_MAX_CACHE_PAGES + 1U, 0)
                     == NEVA_STATUS_INVALID_ARGUMENT,
                     "oversized cache limit rejected");
    failed += expect(pager_object_validate_create(1, 1)
                     == NEVA_STATUS_INVALID_ARGUMENT,
                     "unknown flags rejected");

    NevaObject port;
    NevaObject domain;
    object_init_typed(&port, &fake_port_vtable, NEVA_OBJECT_SERVICE_PORT);
    object_init_typed(&domain, &fake_port_vtable,
                      NEVA_OBJECT_SERVICE_DOMAIN);
    object_acquire(&port); // Simulate the caller's live service-port handle.
    object_acquire(&domain); // Simulate the caller's live service domain.
    PagerObject* first = pager_object_create(&port, &domain, 7, 32);
    PagerObject* second = pager_object_create(&port, &domain, 7, 64);
    failed += expect(first != NULL && second != NULL, "pagers created");
    failed += expect(port.ref_count == 3 && domain.ref_count == 3,
                     "service authority retained");
    if (first && second) {
        NevaPagerInfoV1 info = { 0 };
        pager_object_get_info(first, &info);
        failed += expect(first->base.type == NEVA_OBJECT_PAGER,
                         "typed pager object");
        failed += expect(info.magic == NEVA_PAGER_INFO_MAGIC
                         && info.version == NEVA_PAGER_ABI_VERSION
                         && info.size == sizeof(info) && info.flags == 0,
                         "query header");
        failed += expect(info.pager_id != 0
                         && second->pager_id == info.pager_id + 1,
                         "stable unique identity");
        failed += expect(info.generation == 1
                         && info.cache_limit_pages == 32
                         && info.resident_pages == 0
                         && info.in_flight_requests == 0,
                         "initial query state");
        failed += expect(first->service_port_generation == 7,
                         "service port generation captured");
    }
    if (first) first->base.vtable->destroy(&first->base);
    if (second) second->base.vtable->destroy(&second->base);
    failed += expect(port.ref_count == 1 && domain.ref_count == 1
                     && port_destroyed == 0,
                     "pager teardown releases only retained references");
    object_release(&port);
    object_release(&domain);
    failed += expect(port_destroyed == 2,
                     "service authority lifetime remains independent");

    if (failed != 0) return 1;
    puts("pager_object_test: PASS");
    return 0;
}
