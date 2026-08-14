#include "frame_grant.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mmu.h"
#include "pager_object.h"
#include "thread.h"
#include "vm_object.h"

static _Alignas(USER_PAGE_SIZE) uint8_t fake_frame[USER_PAGE_SIZE];
static int fake_frame_allocated;
static uint32_t fake_frame_references;
static uint32_t fake_frame_pins;
static int fail_next_allocation;
static int fail_next_frame;
static int fail_next_map;
static uintptr_t mapped_address;
static uintptr_t mapped_physical;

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
    if (destination == 0 || !source) return -1;
    memcpy((void*)destination, source, size);
    return 0;
}

uintptr_t pmm_alloc_user_page(void) {
    if (fail_next_frame) {
        fail_next_frame = 0;
        return 0;
    }
    if (fake_frame_allocated) return 0;
    fake_frame_allocated = 1;
    fake_frame_references = 1;
    memset(fake_frame, 0xA5, sizeof(fake_frame));
    return (uintptr_t)fake_frame;
}

int pmm_frame_acquire(uintptr_t physical) {
    if (!fake_frame_allocated || physical != (uintptr_t)fake_frame
        || fake_frame_references == UINT32_MAX) {
        return -1;
    }
    fake_frame_references++;
    return 0;
}

int pmm_frame_release(uintptr_t physical) {
    if (!fake_frame_allocated || physical != (uintptr_t)fake_frame
        || fake_frame_references == 0) {
        return -1;
    }
    fake_frame_references--;
    if (fake_frame_references == 0 && fake_frame_pins == 0) {
        fake_frame_allocated = 0;
    }
    return 0;
}

int pmm_frame_pin(uintptr_t physical) {
    if (!fake_frame_allocated || physical != (uintptr_t)fake_frame) return -1;
    fake_frame_pins++;
    return 0;
}

int pmm_frame_unpin(uintptr_t physical) {
    if (!fake_frame_allocated || physical != (uintptr_t)fake_frame
        || fake_frame_pins == 0) {
        return -1;
    }
    fake_frame_pins--;
    if (fake_frame_references == 0 && fake_frame_pins == 0) {
        fake_frame_allocated = 0;
    }
    return 0;
}

int mmu_map_page(AddressSpace* address_space, uintptr_t virtual,
                 uintptr_t physical, uint64_t flags) {
    if (fail_next_map) {
        fail_next_map = 0;
        return -1;
    }
    if (mapped_address != 0 || physical != (uintptr_t)fake_frame
        || flags != PTE_USER_VM_OBJECT_RW) {
        return -1;
    }
    if (vm_quota_resident_acquire(&address_space->vm) != NEVA_STATUS_OK) {
        return -1;
    }
    if (pmm_frame_acquire(physical) < 0) {
        vm_quota_resident_release(&address_space->vm);
        return -1;
    }
    mapped_address = virtual;
    mapped_physical = physical;
    return 0;
}

uintptr_t mmu_unmap_page(AddressSpace* address_space, uintptr_t virtual) {
    if (virtual != mapped_address || mapped_physical == 0) return 0;
    uintptr_t physical = mapped_physical;
    mapped_address = 0;
    mapped_physical = 0;
    (void)pmm_frame_release(physical);
    vm_quota_resident_release(&address_space->vm);
    return physical;
}

void mmu_prune_empty_user_tables(AddressSpace* address_space,
                                 uintptr_t start, uintptr_t end) {
    (void)address_space;
    (void)start;
    (void)end;
}

static void fake_destroy(NevaObject* object) {
    (void)object;
}

static const INevaObjectVTable fake_vtable = {
    .destroy = fake_destroy,
};

static int expect(int condition, const char* description) {
    if (condition) return 0;
    fprintf(stderr, "FAIL: %s\n", description);
    return 1;
}

int main(void) {
    int failed = 0;
    vm_area_pool_init();

    NevaObject port;
    NevaObject domain;
    object_init_typed(&port, &fake_vtable, NEVA_OBJECT_SERVICE_PORT);
    object_init_typed(&domain, &fake_vtable, NEVA_OBJECT_SERVICE_DOMAIN);
    object_acquire(&port);
    object_acquire(&domain);
    PagerObject* pager = pager_object_create(&port, &domain, 4, 16);
    failed += expect(pager != NULL, "Pager created");
    if (!pager) return 1;
    object_acquire(&pager->base);

    NevaPagerVmObjectCreateV1 request = {
        .magic = NEVA_PAGER_VMO_CREATE_MAGIC,
        .version = NEVA_PAGER_ABI_VERSION,
        .size = sizeof(request),
        .max_prot = VM_PROT_READ,
        .stable_filesystem_id = 11,
        .stable_object_id = 12,
        .object_generation = 7,
        .size_bytes = 2 * USER_PAGE_SIZE,
        .expected_pager_generation = 1,
    };
    NevaStatus status = NEVA_STATUS_BAD_STATE;
    VmObject* object = vm_object_create_pager(pager, &request, &status);
    failed += expect(object != NULL && status == NEVA_STATUS_OK,
                     "pager VMO created");
    if (!object) return 1;
    object_acquire(&object->base);

    failed += expect(frame_grant_create(
                         pager, object, 0, object->generation, 0, &status)
                         == NULL
                     && status == NEVA_STATUS_INVALID_ARGUMENT,
                     "zero cookie rejected");
    failed += expect(frame_grant_create(
                         pager, object, 9, object->generation, 2, &status)
                         == NULL
                     && status == NEVA_STATUS_INVALID_ARGUMENT,
                     "out-of-range page rejected");
    pager->generation++;
    failed += expect(frame_grant_create(
                         pager, object, 9, object->generation, 0, &status)
                         == NULL
                     && status == NEVA_STATUS_STALE,
                     "stale Pager generation rejected");
    pager->generation--;

    fail_next_allocation = 1;
    failed += expect(frame_grant_create(
                         pager, object, 9, object->generation, 0, &status)
                         == NULL
                     && status == NEVA_STATUS_NO_MEMORY
                     && !fake_frame_allocated,
                     "metadata OOM preserves frame baseline");
    fail_next_frame = 1;
    failed += expect(frame_grant_create(
                         pager, object, 9, object->generation, 0, &status)
                         == NULL
                     && status == NEVA_STATUS_NO_MEMORY
                     && !fake_frame_allocated,
                     "frame OOM releases metadata");

    FrameGrant* grant = frame_grant_create(
        pager, object, 9, object->generation, 1, &status);
    failed += expect(grant != NULL && status == NEVA_STATUS_OK,
                     "FrameGrant created");
    if (!grant) return 1;
    object_acquire(&grant->base);
    failed += expect(grant->base.type == NEVA_OBJECT_FRAME_GRANT
                     && fake_frame_allocated && fake_frame_references == 1
                     && fake_frame_pins == 0,
                     "typed grant owns one frame reference");
    int zeroed = 1;
    for (size_t index = 0; index < sizeof(fake_frame); index++) {
        if (fake_frame[index] != 0) zeroed = 0;
    }
    failed += expect(zeroed, "grant frame zeroed before delegation");
    NevaPagerInfoV1 pager_info = { 0 };
    pager_object_get_info(pager, &pager_info);
    failed += expect(pager_info.in_flight_requests == 1,
                     "grant charges one in-flight request");

    AddressSpace address_space = { 0 };
    vm_address_state_init(&address_space.vm);
    NevaThread pager_thread = {
        .address_space = &address_space,
        .id = 41,
    };
    NevaFrameGrantInfoV1 info = { 0 };
    NevaMessage query = {
        .method = FRAME_GRANT_RPC_QUERY,
        .arg0 = (uint64_t)(uintptr_t)&info,
        .arg1 = sizeof(info),
        .caller = &pager_thread,
    };
    failed += expect((NevaStatus)(int64_t)grant->base.vtable->rpc(
                         &grant->base, &query) == NEVA_STATUS_OK
                     && info.magic == NEVA_FRAME_GRANT_MAGIC
                     && info.frame_id == grant->frame_id
                     && info.fault_cookie == 9
                     && info.object_id == object->object_id
                     && info.page_index == 1,
                     "query exposes immutable grant identity");

    NevaMessage map = {
        .method = FRAME_GRANT_RPC_MAP,
        .caller = &pager_thread,
    };
    address_space.vm.quota.pinned_pages = VM_LIMIT_PINNED_PAGES;
    failed += expect((int64_t)grant->base.vtable->rpc(&grant->base, &map)
                         == NEVA_STATUS_QUOTA_EXCEEDED
                     && address_space.vm.areas.area_count == 0
                     && fake_frame_references == 1 && fake_frame_pins == 0
                     && grant->base.ref_count == 1,
                     "pinned-page quota rejects MAP without mutation");
    address_space.vm.quota.pinned_pages = 0;
    int64_t mapping = (int64_t)grant->base.vtable->rpc(&grant->base, &map);
    const VmArea* area = vm_area_find(
        &address_space.vm.areas, (uintptr_t)mapping);
    failed += expect(mapping >= (int64_t)USER_MMAP_BASE
                     && mapping < (int64_t)USER_MMAP_TOP
                     && area && area->kind == VM_AREA_PAGER
                     && area->object == &grant->base
                     && (area->attributes
                         & (VM_AREA_LOCKED | VM_AREA_RESERVED))
                            == (VM_AREA_LOCKED | VM_AREA_RESERVED),
                     "MAP publishes one locked Pager VMA");
    failed += expect(address_space.vm.quota.pinned_pages == 1
                     && address_space.vm.quota.resident_pages == 1
                     && fake_frame_references == 2 && fake_frame_pins == 1
                     && grant->base.ref_count == 2,
                     "MAP charges pin and retains mapping references");
    VmAreaRemoval hostile = { 0 };
    failed += expect(vm_area_remove_prepare(
                         &address_space.vm.areas, (uintptr_t)mapping,
                         (uintptr_t)mapping + USER_PAGE_SIZE, &hostile)
                         == NEVA_STATUS_ACCESS_DENIED,
                     "ordinary munmap cannot remove grant mapping");
    failed += expect((int64_t)grant->base.vtable->rpc(&grant->base, &map)
                         == NEVA_STATUS_BUSY,
                     "duplicate MAP rejected");

    NevaThread wrong_thread = {
        .address_space = &address_space,
        .id = 42,
    };
    failed += expect(frame_grant_unmap(grant, &wrong_thread)
                         == NEVA_STATUS_ACCESS_DENIED
                     && fake_frame_references == 2 && fake_frame_pins == 1,
                     "wrong process cannot revoke grant mapping");
    NevaMessage invalid_unmap = {
        .method = FRAME_GRANT_RPC_UNMAP,
        .arg0 = 1,
        .caller = &pager_thread,
    };
    failed += expect((NevaStatus)(int64_t)grant->base.vtable->rpc(
                         &grant->base, &invalid_unmap)
                         == NEVA_STATUS_INVALID_ARGUMENT,
                     "UNMAP rejects reserved arguments");

    NevaMessage unmap = {
        .method = FRAME_GRANT_RPC_UNMAP,
        .caller = &pager_thread,
    };
    failed += expect((NevaStatus)(int64_t)grant->base.vtable->rpc(
                         &grant->base, &unmap) == NEVA_STATUS_OK
                     && address_space.vm.areas.area_count == 0
                     && address_space.vm.quota.pinned_pages == 0
                     && address_space.vm.quota.resident_pages == 0
                     && fake_frame_references == 1 && fake_frame_pins == 0
                     && grant->base.ref_count == 1,
                     "UNMAP restores exact mapping and quota baseline");
    failed += expect((NevaStatus)(int64_t)grant->base.vtable->rpc(
                         &grant->base, &unmap) == NEVA_STATUS_NOT_FOUND,
                     "duplicate UNMAP rejected");

    fail_next_map = 1;
    failed += expect((int64_t)grant->base.vtable->rpc(&grant->base, &map)
                         == NEVA_STATUS_NO_MEMORY
                     && address_space.vm.areas.area_count == 0
                     && address_space.vm.quota.pinned_pages == 0
                     && address_space.vm.quota.resident_pages == 0
                     && fake_frame_references == 1 && fake_frame_pins == 0
                     && grant->base.ref_count == 1,
                     "mapping failure rolls back every resource");
    mapping = (int64_t)grant->base.vtable->rpc(&grant->base, &map);
    failed += expect(mapping >= (int64_t)USER_MMAP_BASE,
                     "grant remapped for teardown test");
    frame_grant_unmap_all(&pager_thread);
    failed += expect(address_space.vm.areas.area_count == 0
                     && pager_thread.pager_grant_mapping.object == NULL
                     && fake_frame_references == 1 && fake_frame_pins == 0,
                     "process cleanup revokes grant mapping");

    object_release(&grant->base);
    pager_object_get_info(pager, &pager_info);
    failed += expect(!fake_frame_allocated
                     && pager_info.in_flight_requests == 0,
                     "last grant release frees frame and request charge");
    object_release(&object->base);
    object_release(&pager->base);
    object_release(&port);
    object_release(&domain);

    if (failed != 0) return 1;
    puts("frame_grant_test: PASS");
    return 0;
}
