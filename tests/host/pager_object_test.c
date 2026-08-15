#include "pager_object.h"
#include "vm_object.h"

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

#include <stdio.h>
#include <stdlib.h>

static int port_destroyed;
static int fail_next_allocation;

void* kmalloc(size_t size) {
    if (fail_next_allocation) {
        fail_next_allocation = 0;
        return NULL;
    }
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
    if (first) object_acquire(&first->base); // Simulate Pager handle ownership.
    if (second) object_acquire(&second->base);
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
        pager_object_record_cache_hit(first);
        pager_object_record_cache_miss(first);
        uint64_t irq_state = spinlock_acquire_irqsave(&first->lock);
        pager_object_record_evictions_locked(first, 2);
        first->recursion_rejects = 1;
        spinlock_release(&first->lock);
        spinlock_irq_restore(irq_state);
        NevaPagerStatsV1 stats = { 0 };
        pager_object_get_stats(first, &stats);
        failed += expect(stats.magic == NEVA_PAGER_STATS_MAGIC
                         && stats.version == NEVA_PAGER_ABI_VERSION
                         && stats.size == sizeof(stats) && stats.flags == 0
                         && stats.pager_id == info.pager_id
                         && stats.generation == info.generation
                         && stats.cache_hits == 1 && stats.cache_misses == 1
                         && stats.cache_evictions == 2
                         && stats.recursion_rejects == 1,
                         "cache statistics are monotonic and queryable");

        NevaPagerVmObjectCreateV1 create = {
            .magic = NEVA_PAGER_VMO_CREATE_MAGIC,
            .version = NEVA_PAGER_ABI_VERSION,
            .size = sizeof(create),
            .flags = VM_OBJECT_FLAG_EXECUTABLE,
            .max_prot = VM_PROT_READ | VM_PROT_EXEC,
            .stable_filesystem_id = 0x101,
            .stable_object_id = 0x202,
            .object_generation = 3,
            .size_bytes = 2 * USER_PAGE_SIZE,
            .pager_offset = 4 * USER_PAGE_SIZE,
            .expected_pager_generation = 1,
        };
        failed += expect(vm_object_validate_pager_create(&create)
                         == NEVA_STATUS_OK, "pager VMO request valid");
        NevaPagerVmObjectCreateV1 invalid = create;
        invalid.size_bytes--;
        failed += expect(vm_object_validate_pager_create(&invalid)
                         == NEVA_STATUS_INVALID_ARGUMENT,
                         "unaligned pager VMO rejected");
        invalid = create;
        invalid.max_prot |= VM_PROT_WRITE;
        failed += expect(vm_object_validate_pager_create(&invalid)
                         == NEVA_STATUS_ACCESS_DENIED,
                         "writable executable VMO rejected");
        invalid = create;
        invalid.flags = 0;
        failed += expect(vm_object_validate_pager_create(&invalid)
                         == NEVA_STATUS_ACCESS_DENIED,
                         "execute flag mismatch rejected");

        NevaStatus create_status = NEVA_STATUS_BAD_STATE;
        VmObject* file = vm_object_create_pager(
            first, &create, &create_status);
        failed += expect(file != NULL && create_status == NEVA_STATUS_OK,
                         "pager VMO created");
        if (file) {
            NevaVmObjectInfoV1 file_info = { 0 };
            vm_object_get_info(file, &file_info);
            failed += expect(file->pager == first && first->base.ref_count == 2,
                             "pager VMO retains Pager");
            failed += expect(file->stable_filesystem_id == 0x101
                             && file->stable_object_id == 0x202
                             && file->backing_generation == 3
                             && file->pager_generation == 1
                             && file->pager_offset == 4 * USER_PAGE_SIZE,
                             "stable backing identity retained");
            failed += expect(file_info.flags
                                 == (VM_OBJECT_FLAG_PAGER_BACKED
                                     | VM_OBJECT_FLAG_EXECUTABLE)
                             && file_info.max_prot
                                 == (VM_PROT_READ | VM_PROT_EXEC)
                             && file_info.pager_id == first->pager_id,
                             "pager VMO query state");
            file->base.vtable->destroy(&file->base);
        }
        failed += expect(first->base.ref_count == 1,
                         "pager VMO releases Pager");
        fail_next_allocation = 1;
        failed += expect(vm_object_create_pager(
                             first, &create, &create_status) == NULL
                         && create_status == NEVA_STATUS_NO_MEMORY
                         && first->base.ref_count == 1,
                         "pager VMO allocation failure rolls back");
        invalid = create;
        invalid.expected_pager_generation = 2;
        failed += expect(vm_object_create_pager(
                             first, &invalid, &create_status) == NULL
                         && create_status == NEVA_STATUS_STALE
                         && first->base.ref_count == 1,
                         "stale Pager generation rolls back");
    }
    if (first) object_release(&first->base);
    if (second) object_release(&second->base);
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
