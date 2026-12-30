#include "frame_grant.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mmu.h"
#include "pager_object.h"
#include "pager_request.h"
#include "pager_wait.h"
#include "service_runtime.h"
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
static uint32_t instruction_syncs;
static pthread_mutex_t frame_barrier_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t frame_barrier_condition = PTHREAD_COND_INITIALIZER;
static int block_next_frame;
static int frame_allocation_waiting;
static uint32_t scheduler_pins;
static int fail_next_scheduler_pin;
static pthread_mutex_t fake_scheduler_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t pager_wait_race_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pager_wait_race_condition = PTHREAD_COND_INITIALIZER;
static int pager_wait_race_arrivals;
static int pager_wait_race_started;
static NevaStatus fail_next_pager_delivery;
static int pager_delivery_queued;
static NevaPagerFaultV1 queued_pager_fault;
static NevaObject* queued_pager_grant;
static ServiceKernelCallCompletion queued_pager_completion;
static void* queued_pager_context;
static NevaThread* truncate_threads[NEVA_MAX_THREADS];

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

NevaStatus scheduler_thread_acquire(NevaThread* thread) {
    if (!thread) return NEVA_STATUS_INVALID_ARGUMENT;
    if (fail_next_scheduler_pin) {
        fail_next_scheduler_pin = 0;
        return NEVA_STATUS_CANCELLED;
    }
    scheduler_pins++;
    return NEVA_STATUS_OK;
}

void scheduler_thread_release(NevaThread* thread) {
    if (thread && scheduler_pins > 0) scheduler_pins--;
}

NevaThread* scheduler_find_by_pid(uint32_t pid) {
    (void)pid;
    return NULL;
}

NevaThread* scheduler_get_thread(int index) {
    if (index < 0 || index >= NEVA_MAX_THREADS || !truncate_threads[index]) {
        return NULL;
    }
    return scheduler_thread_acquire(truncate_threads[index]) == NEVA_STATUS_OK
        ? truncate_threads[index] : NULL;
}

NevaStatus service_port_enqueue_pager_fault(
        NevaObject* object, uint32_t expected_generation,
        const NevaPagerFaultV1* fault, NevaObject* frame_grant,
        ServiceKernelCallCompletion completion, void* context) {
    if (!object || object->type != NEVA_OBJECT_SERVICE_PORT
        || expected_generation == 0 || !fault || !frame_grant
        || !completion || !context || pager_delivery_queued) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (fail_next_pager_delivery != NEVA_STATUS_OK) {
        NevaStatus status = fail_next_pager_delivery;
        fail_next_pager_delivery = NEVA_STATUS_OK;
        return status;
    }
    pager_delivery_queued = 1;
    queued_pager_fault = *fault;
    queued_pager_grant = object_acquire(frame_grant);
    queued_pager_completion = completion;
    queued_pager_context = context;
    return NEVA_STATUS_OK;
}

NevaStatus service_port_cancel_pager_fault(NevaObject* object,
                                           uint64_t fault_cookie) {
    if (!object || object->type != NEVA_OBJECT_SERVICE_PORT
        || fault_cookie == 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (!pager_delivery_queued
        || queued_pager_fault.fault_cookie != fault_cookie) {
        return NEVA_STATUS_NOT_FOUND;
    }
    ServiceKernelCallCompletion completion = queued_pager_completion;
    void* context = queued_pager_context;
    NevaObject* grant = queued_pager_grant;
    pager_delivery_queued = 0;
    queued_pager_grant = NULL;
    queued_pager_completion = NULL;
    queued_pager_context = NULL;
    completion(context, NEVA_STATUS_CANCELLED, NULL);
    object_release(grant);
    return NEVA_STATUS_OK;
}

static void complete_pager_delivery(NevaStatus status,
                                    NevaThread* server) {
    ServiceKernelCallCompletion completion = queued_pager_completion;
    void* context = queued_pager_context;
    NevaObject* grant = queued_pager_grant;
    pager_delivery_queued = 0;
    queued_pager_grant = NULL;
    queued_pager_completion = NULL;
    queued_pager_context = NULL;
    completion(context, status, server);
    object_release(grant);
}

NevaStatus scheduler_pager_wait_begin(PagerRequestWaiter* waiter) {
    pthread_mutex_lock(&fake_scheduler_lock);
    NevaStatus status = pager_wait_state_begin(waiter);
    pthread_mutex_unlock(&fake_scheduler_lock);
    return status;
}

NevaStatus scheduler_pager_wait_complete(PagerRequestWaiter* waiter,
                                         NevaStatus terminal_status) {
    pthread_mutex_lock(&fake_scheduler_lock);
    NevaStatus status = pager_wait_state_complete(waiter, terminal_status);
    if (status == NEVA_STATUS_OK) pager_request_waiter_unpin(waiter);
    pthread_mutex_unlock(&fake_scheduler_lock);
    return status;
}

int scheduler_commit_current_block(NevaThread* thread) {
    pthread_mutex_lock(&fake_scheduler_lock);
    int must_switch = thread && thread->state == THREAD_BLOCKED;
    if (thread && !must_switch && thread->state == THREAD_READY) {
        thread->state = THREAD_RUNNING;
    }
    pthread_mutex_unlock(&fake_scheduler_lock);
    return must_switch;
}

void scheduler_cancel_current_block(NevaThread* thread) {
    pthread_mutex_lock(&fake_scheduler_lock);
    PagerRequestWaiter* waiter = pager_wait_state_cancel(thread, 0);
    if (thread && thread->state == THREAD_BLOCKED) {
        thread->state = THREAD_RUNNING;
    }
    pthread_mutex_unlock(&fake_scheduler_lock);
    if (waiter) {
        (void)pager_request_waiter_finish_scheduler_cancel(waiter, NULL);
    }
}

typedef struct {
    PagerRequestWaiter* waiter;
    NevaThread* thread;
    NevaStatus status;
} PagerWaitRaceContext;

static void pager_wait_race_arrive(void) {
    pthread_mutex_lock(&pager_wait_race_lock);
    pager_wait_race_arrivals++;
    pthread_cond_broadcast(&pager_wait_race_condition);
    while (!pager_wait_race_started) {
        pthread_cond_wait(&pager_wait_race_condition, &pager_wait_race_lock);
    }
    pthread_mutex_unlock(&pager_wait_race_lock);
}

static void* pager_wait_complete_worker(void* argument) {
    PagerWaitRaceContext* context = (PagerWaitRaceContext*)argument;
    pager_wait_race_arrive();
    context->status = pager_request_waiter_wake(context->waiter);
    return NULL;
}

static void* pager_wait_cancel_worker(void* argument) {
    PagerWaitRaceContext* context = (PagerWaitRaceContext*)argument;
    pager_wait_race_arrive();
    pthread_mutex_lock(&fake_scheduler_lock);
    PagerRequestWaiter* waiter = pager_wait_state_cancel(context->thread, 1);
    pthread_mutex_unlock(&fake_scheduler_lock);
    context->status = waiter
        ? pager_request_waiter_finish_scheduler_cancel(waiter, NULL)
        : NEVA_STATUS_NOT_FOUND;
    return NULL;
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
    pthread_mutex_lock(&frame_barrier_lock);
    if (block_next_frame) {
        block_next_frame = 0;
        frame_allocation_waiting = 1;
        pthread_cond_broadcast(&frame_barrier_condition);
        while (frame_allocation_waiting) {
            pthread_cond_wait(&frame_barrier_condition,
                              &frame_barrier_lock);
        }
    }
    pthread_mutex_unlock(&frame_barrier_lock);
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

uint32_t pmm_frame_refcount(uintptr_t physical) {
    return fake_frame_allocated && physical == (uintptr_t)fake_frame
        ? fake_frame_references : 0;
}

uint32_t pmm_frame_pincount(uintptr_t physical) {
    return fake_frame_allocated && physical == (uintptr_t)fake_frame
        ? fake_frame_pins : 0;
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
        || (flags != PTE_USER_VM_OBJECT_RW
            && flags != PTE_USER_VM_OBJECT_RO
            && flags != PTE_USER_VM_OBJECT_RX)) {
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

void mmu_sync_instruction_page(uintptr_t physical) {
    if (physical == (uintptr_t)fake_frame) instruction_syncs++;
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

uintptr_t mmu_get_physical(AddressSpace* address_space, uintptr_t virtual) {
    (void)address_space;
    return virtual == mapped_address ? mapped_physical : 0;
}

int mmu_prepare_user_tables(AddressSpace* address_space, uintptr_t start,
                            uintptr_t end) {
    return address_space && start < end ? 0 : -1;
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

static void fake_backing_destroy(VmAreaBacking* backing) {
    (void)backing;
}

static const INevaObjectVTable fake_vtable = {
    .destroy = fake_destroy,
};

static int expect(int condition, const char* description) {
    if (condition) return 0;
    fprintf(stderr, "FAIL: %s\n", description);
    return 1;
}

typedef struct {
    PagerObject* pager;
    VmObject* object;
    PagerRequestSnapshot snapshot;
    NevaStatus status;
} RequestThreadContext;

static void* begin_request_thread(void* context_pointer) {
    RequestThreadContext* context = (RequestThreadContext*)context_pointer;
    context->status = pager_request_begin(
        context->pager, context->object, 0, PAGER_ACCESS_READ,
        &context->snapshot);
    return NULL;
}

int main(void) {
    int failed = 0;
    vm_area_pool_init();
    vm_area_register_rmap_hooks(vm_object_rmap_link, vm_object_rmap_unlink);

    NevaObject port;
    NevaObject domain;
    object_init_typed(&port, &fake_vtable, NEVA_OBJECT_SERVICE_PORT);
    object_init_typed(&domain, &fake_vtable, NEVA_OBJECT_SERVICE_DOMAIN);
    object_acquire(&port);
    object_acquire(&domain);
    PagerObject* pager = pager_object_create(&port, &domain, 4, 1);
    failed += expect(pager != NULL, "Pager created");
    if (!pager) return 1;
    object_acquire(&pager->base);

    NevaPagerVmObjectCreateV1 request = {
        .magic = NEVA_PAGER_VMO_CREATE_MAGIC,
        .version = NEVA_PAGER_ABI_VERSION,
        .size = sizeof(request),
        .max_prot = VM_PROT_READ | VM_PROT_WRITE,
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

    uint64_t initial_cache_limit = pager->cache_limit_pages;
    pager->cache_limit_pages = 64;
    pager->resident_pages = PAGER_REQUEST_MAX_IN_FLIGHT;
    PagerRequestSnapshot resident_above_request_limit = { 0 };
    failed += expect(pager_request_begin(
                         pager, object, 1, PAGER_ACCESS_READ,
                         &resident_above_request_limit) == NEVA_STATUS_OK,
                     "resident cache may exceed the in-flight request bound");
    if (resident_above_request_limit.cookie) {
        failed += expect(pager_request_complete_failure(
                             pager, resident_above_request_limit.cookie,
                             NEVA_STATUS_CANCELLED, NULL) == NEVA_STATUS_OK,
                         "resident-limit probe releases its request");
        pager_request_snapshot_release(&resident_above_request_limit);
    }
    pager->resident_pages = 0;
    pager->cache_limit_pages = initial_cache_limit;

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
    failed += expect(pager_info.in_flight_requests == 0,
                     "unpublished grant does not charge a request");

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
    failed += expect(frame_grant_revoke(
                         grant, NULL, NEVA_STATUS_CANCELLED) == NEVA_STATUS_OK
                     && frame_grant_is_terminal(grant)
                     && fake_frame_allocated && fake_frame_pins == 1,
                     "dying mapped owner defers only physical grant teardown");
    frame_grant_unmap_all(&pager_thread);
    failed += expect(address_space.vm.areas.area_count == 0
                     && pager_thread.pager_grant_mapping.object == NULL
                     && !fake_frame_allocated && fake_frame_references == 0
                     && fake_frame_pins == 0,
                     "process cleanup finishes deferred grant revocation");

    object_release(&grant->base);
    pager_object_get_info(pager, &pager_info);
    failed += expect(!fake_frame_allocated
                     && pager_info.in_flight_requests == 0,
                     "last terminal grant release preserves frame baseline");

    uintptr_t resident_frame = pmm_alloc_user_page();
    FrameGrant* writeback_grant = frame_grant_create_resident(
        pager, object, 10, object->generation, 0, resident_frame, &status);
    failed += expect(writeback_grant != NULL && status == NEVA_STATUS_OK
                     && fake_frame_references == 2,
                     "writeback grant retains an existing resident frame");
    if (!writeback_grant) return 1;
    object_acquire(&writeback_grant->base);
    frame_grant_get_info(writeback_grant, &info);
    failed += expect(info.flags == FRAME_GRANT_FLAG_READ_ONLY
                     && info.fault_cookie == 10 && info.page_index == 0,
                     "writeback grant advertises immutable read-only access");
    map.caller = &pager_thread;
    mapping = (int64_t)writeback_grant->base.vtable->rpc(
        &writeback_grant->base, &map);
    area = vm_area_find(&address_space.vm.areas, (uintptr_t)mapping);
    uintptr_t stolen = 0;
    failed += expect(mapping >= (int64_t)USER_MMAP_BASE
                     && area && area->prot == VM_PROT_READ
                     && area->max_prot == VM_PROT_READ
                     && frame_grant_take_frame(
                            writeback_grant, &pager_thread, &stolen)
                            == NEVA_STATUS_INVALID_ARGUMENT
                     && stolen == 0,
                     "writeback grant maps read-only and cannot transfer ownership");
    unmap.caller = &pager_thread;
    failed += expect((NevaStatus)(int64_t)writeback_grant->base.vtable->rpc(
                         &writeback_grant->base, &unmap) == NEVA_STATUS_OK
                     && frame_grant_revoke(
                            writeback_grant, &pager_thread,
                            NEVA_STATUS_STALE) == NEVA_STATUS_OK
                     && fake_frame_references == 1,
                     "writeback grant teardown preserves the resident owner");
    object_release(&writeback_grant->base);
    failed += expect(pmm_frame_release(resident_frame) == 0
                     && !fake_frame_allocated,
                     "resident owner release restores the frame baseline");

    RequestThreadContext creator = {
        .pager = pager,
        .object = object,
        .status = NEVA_STATUS_BAD_STATE,
    };
    pthread_mutex_lock(&frame_barrier_lock);
    block_next_frame = 1;
    pthread_mutex_unlock(&frame_barrier_lock);
    pthread_t creator_thread;
    int thread_status = pthread_create(
        &creator_thread, NULL, begin_request_thread, &creator);
    failed += expect(thread_status == 0,
                     "request creator thread started");
    if (thread_status != 0) return 1;
    pthread_mutex_lock(&frame_barrier_lock);
    while (!frame_allocation_waiting) {
        pthread_cond_wait(&frame_barrier_condition, &frame_barrier_lock);
    }
    pthread_mutex_unlock(&frame_barrier_lock);
    PagerRequestSnapshot preparing_duplicate = { 0 };
    failed += expect(pager_request_begin(
                         pager, object, 0, PAGER_ACCESS_READ,
                         &preparing_duplicate) == NEVA_STATUS_BUSY
                     && !preparing_duplicate.grant
                     && !fake_frame_allocated
                     && pager->in_flight_requests == 1,
                     "concurrent duplicate joins no second frame allocation");
    pthread_mutex_lock(&frame_barrier_lock);
    frame_allocation_waiting = 0;
    pthread_cond_broadcast(&frame_barrier_condition);
    pthread_mutex_unlock(&frame_barrier_lock);
    failed += expect(pthread_join(creator_thread, NULL) == 0,
                     "request creator thread joined");
    PagerRequestSnapshot first = creator.snapshot;
    status = creator.status;
    pager_object_get_info(pager, &pager_info);
    failed += expect(status == NEVA_STATUS_OK && first.created
                     && first.cookie != 0 && first.grant
                     && pager_info.in_flight_requests == 1
                     && fake_frame_allocated && fake_frame_references == 1,
                     "request publication owns one cookie and frame");

    PagerRequestSnapshot duplicate = { 0 };
    uint64_t request_cookie = first.cookie;
    status = pager_request_begin(
        pager, object, 0, PAGER_ACCESS_READ, &duplicate);
    failed += expect(status == NEVA_STATUS_OK && !duplicate.created
                     && duplicate.cookie == first.cookie
                     && duplicate.grant == first.grant
                     && duplicate.grant->frame_id == first.grant->frame_id
                     && fake_frame_references == 1,
                     "duplicate request coalesces without another frame");

    AddressSpace first_fault_space = { 0 };
    AddressSpace second_fault_space = { 0 };
    vm_address_state_init(&first_fault_space.vm);
    vm_address_state_init(&second_fault_space.vm);
    NevaThread first_fault_thread = {
        .address_space = &first_fault_space,
        .id = 51,
    };
    NevaThread second_fault_thread = {
        .address_space = &second_fault_space,
        .id = 52,
    };
    PagerRequestWaiter* first_waiter = NULL;
    PagerRequestWaiter* second_waiter = NULL;
    failed += expect(pager_request_waiter_enqueue_blocked(
                         &first, &first_fault_thread, &first_fault_space,
                         USER_MMAP_BASE, PAGER_ACCESS_READ, &first_waiter)
                         == NEVA_STATUS_OK
                     && pager_request_waiter_enqueue_blocked(
                            &duplicate, &second_fault_thread,
                            &second_fault_space, USER_MMAP_BASE,
                            PAGER_ACCESS_READ, &second_waiter)
                            == NEVA_STATUS_OK
                     && first.request->waiter_count == 2
                     && first.request->wait_head == first_waiter
                     && first.request->wait_tail == second_waiter
                     && first_fault_space.vm.lifetime_state == 2
                     && second_fault_space.vm.lifetime_state == 2
                     && scheduler_pins == 2,
                     "fault waiters retain FIFO thread and address-space pins");
    failed += expect(first_fault_thread.state == THREAD_BLOCKED
                     && second_fault_thread.state == THREAD_BLOCKED
                     && first_fault_thread.wait.reason == BLOCK_REASON_PAGER
                     && second_fault_thread.wait.reason == BLOCK_REASON_PAGER
                     && first_fault_thread.wait.source == first_waiter
                     && second_fault_thread.wait.source == second_waiter,
                     "fault waiters own exact scheduler block records");
    failed += expect(pager_request_publish(&first) == NEVA_STATUS_OK
                     && pager_request_publish(&duplicate)
                            == NEVA_STATUS_ALREADY_EXISTS
                     && pager_delivery_queued
                     && queued_pager_grant == &first.grant->base
                     && queued_pager_fault.magic == NEVA_PAGER_FAULT_MAGIC
                     && queued_pager_fault.version == NEVA_PAGER_ABI_VERSION
                     && queued_pager_fault.size == sizeof(queued_pager_fault)
                     && queued_pager_fault.request == PAGER_REQUEST_PAGE_IN
                     && queued_pager_fault.access == PAGER_ACCESS_READ
                     && queued_pager_fault.fault_cookie == first.cookie
                     && queued_pager_fault.pager_id == pager->pager_id
                     && queued_pager_fault.pager_generation
                            == pager->generation
                     && queued_pager_fault.object_id == object->object_id
                     && queued_pager_fault.object_generation
                            == object->generation
                     && queued_pager_fault.page_index == 0
                     && queued_pager_fault.frame_handle == 0,
                     "one request publishes one unbound pager fault record");
    complete_pager_delivery(NEVA_STATUS_OK, &pager_thread);
    failed += expect(!pager_delivery_queued
                     && first.request->delivery_state
                            == PAGER_DELIVERY_ACKNOWLEDGED
                     && first_fault_thread.state == THREAD_BLOCKED
                     && second_fault_thread.state == THREAD_BLOCKED
                     && scheduler_pins == 2,
                     "delivery reply acknowledges without waking fault waiters");
    failed += expect(pager_request_waiter_wake(first_waiter)
                         == NEVA_STATUS_INVALID_ARGUMENT
                     && first.request->waiter_count == 2,
                     "linked waiter cannot bypass terminal or cancellation");
    PagerRequestWaiter* rejected_waiter = NULL;
    AddressSpace busy_fault_space = { 0 };
    vm_address_state_init(&busy_fault_space.vm);
    NevaThread busy_fault_thread = {
        .address_space = &busy_fault_space,
        .id = 53,
        .state = THREAD_BLOCKED,
        .wait = {
            .reason = BLOCK_REASON_EVENT,
        },
    };
    failed += expect(pager_request_waiter_enqueue_blocked(
                         &first, &busy_fault_thread, &busy_fault_space,
                         USER_MMAP_BASE + USER_PAGE_SIZE,
                         PAGER_ACCESS_READ, &rejected_waiter)
                         == NEVA_STATUS_BUSY
                     && !rejected_waiter && first.request->waiter_count == 2
                     && busy_fault_thread.wait.reason == BLOCK_REASON_EVENT
                     && busy_fault_space.vm.lifetime_state == 1
                     && scheduler_pins == 2,
                     "failed scheduler admission rolls back waiter ownership");
    failed += expect(pager_request_waiter_enqueue(
                         &first, &first_fault_thread, &first_fault_space,
                         USER_MMAP_BASE + USER_PAGE_SIZE,
                         PAGER_ACCESS_READ, &rejected_waiter)
                         == NEVA_STATUS_ALREADY_EXISTS
                     && !rejected_waiter && scheduler_pins == 2
                     && first_fault_space.vm.lifetime_state == 2,
                     "one thread cannot join the same request twice");
    AddressSpace closed_fault_space = { 0 };
    vm_address_state_init(&closed_fault_space.vm);
    closed_fault_space.vm.lifetime_state |= VM_ADDRESS_DESTROYING;
    NevaThread closed_fault_thread = {
        .address_space = &closed_fault_space,
        .id = 54,
    };
    failed += expect(pager_request_waiter_enqueue(
                         &first, &closed_fault_thread, &closed_fault_space,
                         USER_MMAP_BASE + 2 * USER_PAGE_SIZE,
                         PAGER_ACCESS_READ, &rejected_waiter)
                         == NEVA_STATUS_NOT_FOUND
                     && !rejected_waiter && scheduler_pins == 2,
                     "closed address space rejects waiter pinning");
    fail_next_scheduler_pin = 1;
    failed += expect(pager_request_waiter_enqueue(
                         &first, &pager_thread, &address_space,
                         USER_MMAP_BASE + 2 * USER_PAGE_SIZE,
                         PAGER_ACCESS_READ, &rejected_waiter)
                         == NEVA_STATUS_CANCELLED
                     && !rejected_waiter && scheduler_pins == 2
                     && address_space.vm.lifetime_state == 1,
                     "dying thread rejection rolls back address-space pin");
    first.request->waiter_count = PAGER_REQUEST_MAX_WAITERS;
    failed += expect(pager_request_waiter_enqueue(
                         &first, &pager_thread, &address_space,
                         USER_MMAP_BASE + 2 * USER_PAGE_SIZE,
                         PAGER_ACCESS_READ, &rejected_waiter)
                         == NEVA_STATUS_LIMIT_REACHED
                     && !rejected_waiter && scheduler_pins == 2
                     && address_space.vm.lifetime_state == 1,
                     "waiter bound rejects admission without leaking pins");
    first.request->waiter_count = 2;
    fail_next_allocation = 1;
    failed += expect(pager_request_waiter_enqueue(
                         &first, &pager_thread, &address_space,
                         USER_MMAP_BASE + 2 * USER_PAGE_SIZE,
                         PAGER_ACCESS_READ, &rejected_waiter)
                         == NEVA_STATUS_NO_MEMORY
                     && !rejected_waiter && scheduler_pins == 2
                     && first.request->waiter_count == 2,
                     "waiter metadata OOM preserves the FIFO baseline");
    uint32_t snapshot_ref_baseline = first.request->snapshot_refs;
    first.request->snapshot_refs = UINT32_MAX;
    PagerRequestSnapshot overflow = { 0 };
    failed += expect(pager_request_begin(
                         pager, object, 0, PAGER_ACCESS_READ, &overflow)
                         == NEVA_STATUS_LIMIT_REACHED
                     && !overflow.grant,
                     "duplicate snapshot reference overflow fails closed");
    first.request->snapshot_refs = snapshot_ref_baseline;
    PagerRequestSnapshot limited = { 0 };
    failed += expect(pager_request_begin(
                         pager, object, 1, PAGER_ACCESS_READ, &limited)
                         == NEVA_STATUS_QUOTA_EXCEEDED
                     && !limited.grant && fake_frame_references == 1,
                     "request limit rejects a second key transactionally");
    failed += expect(pager_request_begin(
                         pager, object, 0, PAGER_ACCESS_EXECUTE, &limited)
                         == NEVA_STATUS_ACCESS_DENIED
                     && pager_request_begin(
                            pager, object, 0, (PagerAccess)99, &limited)
                            == NEVA_STATUS_INVALID_ARGUMENT,
                     "request access is constrained by the VMO ceiling");
    failed += expect(pager_request_fail(
                         pager, first.cookie, NEVA_STATUS_ACCESS_DENIED,
                         &pager_thread) == NEVA_STATUS_INVALID_ARGUMENT
                     && pager_request_fail(
                            pager, first.cookie + 1000, NEVA_STATUS_IO,
                            &pager_thread) == NEVA_STATUS_STALE,
                     "terminal status and cookie validation fail closed");

    mapping = frame_grant_map(first.grant, &pager_thread);
    failed += expect(mapping >= (int64_t)USER_MMAP_BASE
                     && fake_frame_references == 2 && fake_frame_pins == 1,
                     "active request grant maps for pager fill");
    pager_thread.pager_grant_mapping.owner_id++;
    failed += expect(pager_request_fail(
                         pager, first.cookie, NEVA_STATUS_IO,
                         &pager_thread) == NEVA_STATUS_ACCESS_DENIED
                     && !frame_grant_is_terminal(first.grant),
                     "failed mapped-record revoke restores active state");
    pager_thread.pager_grant_mapping.owner_id--;
    failed += expect(pager_request_fail(
                         pager, first.cookie, NEVA_STATUS_IO,
                         &wrong_thread) == NEVA_STATUS_ACCESS_DENIED,
                     "wrong process cannot fail a mapped request");
    pager_object_get_info(pager, &pager_info);
    failed += expect(!frame_grant_is_terminal(first.grant)
                     && pager_info.in_flight_requests == 1
                     && fake_frame_references == 2 && fake_frame_pins == 1,
                     "failed revoke preserves the active mapping and request");
    status = pager_request_fail(
        pager, first.cookie, NEVA_STATUS_IO, &pager_thread);
    pager_object_get_info(pager, &pager_info);
    failed += expect(status == NEVA_STATUS_OK
                     && pager_info.in_flight_requests == 0
                     && address_space.vm.areas.area_count == 0
                     && address_space.vm.quota.pinned_pages == 0
                     && address_space.vm.quota.resident_pages == 0
                     && !fake_frame_allocated
                     && frame_grant_map(first.grant, &pager_thread)
                            == NEVA_STATUS_STALE,
                     "terminal failure revokes mapping frame and request");
    failed += expect(pager_request_fail(
                         pager, first.cookie, NEVA_STATUS_IO,
                         &pager_thread) == NEVA_STATUS_STALE,
                     "terminal cookie cannot be reused");
    PagerRequestWaiter* completed_waiter = NULL;
    failed += expect(pager_request_waiter_take(
                         pager, first.cookie, &completed_waiter)
                         == NEVA_STATUS_OK
                     && completed_waiter == first_waiter
                     && completed_waiter->completion_status == NEVA_STATUS_IO
                     && first.request->waiter_count == 1,
                     "terminal waiter drain preserves FIFO order");
    failed += expect(pager_request_waiter_wake(completed_waiter)
                         == NEVA_STATUS_OK,
                     "terminal waiter wakes with one ownership release");
    completed_waiter = NULL;
    failed += expect(first_fault_thread.state == THREAD_READY
                     && first_fault_thread.wait.reason == BLOCK_REASON_NONE
                     && (first_fault_thread.signals.pending & (1U << SIGBUS))
                     && (first_fault_thread.signals.synchronous
                            & (1U << SIGBUS))
                     && first_fault_space.vm.lifetime_state == 1
                     && second_fault_space.vm.lifetime_state == 2
                     && scheduler_pins == 1,
                     "first terminal waiter receives SIGBUS and releases pins");
    pager_request_snapshot_release(&duplicate);
    pager_request_snapshot_release(&first);
    failed += expect(pager->requests != NULL,
                     "terminal metadata remains owned by its final waiter");
    failed += expect(pager_request_waiter_take(
                         pager, request_cookie, &completed_waiter)
                         == NEVA_STATUS_OK
                     && completed_waiter == second_waiter
                     && completed_waiter->completion_status == NEVA_STATUS_IO,
                     "final terminal waiter drains after snapshots release");
    failed += expect(pager_request_waiter_wake(completed_waiter)
                         == NEVA_STATUS_OK,
                     "final waiter wake succeeds");
    completed_waiter = NULL;
    failed += expect(pager->requests == NULL
                     && second_fault_thread.state == THREAD_READY
                     && second_fault_thread.wait.reason == BLOCK_REASON_NONE
                     && (second_fault_thread.signals.pending & (1U << SIGBUS))
                     && (second_fault_thread.signals.synchronous
                            & (1U << SIGBUS))
                     && first_fault_space.vm.lifetime_state == 1
                     && second_fault_space.vm.lifetime_state == 1
                     && scheduler_pins == 0
                     && pager_request_waiter_take(
                            pager, request_cookie, &completed_waiter)
                            == NEVA_STATUS_STALE,
                     "final waiter releases terminal metadata and every pin");

    fail_next_allocation = 1;
    PagerRequestSnapshot failed_request = { 0 };
    failed += expect(pager_request_begin(
                         pager, object, 1, PAGER_ACCESS_READ,
                         &failed_request) == NEVA_STATUS_NO_MEMORY
                     && pager->in_flight_requests == 0
                     && !fake_frame_allocated,
                     "request metadata OOM preserves every baseline");
    fail_next_frame = 1;
    failed += expect(pager_request_begin(
                         pager, object, 1, PAGER_ACCESS_READ,
                         &failed_request) == NEVA_STATUS_NO_MEMORY
                     && pager->in_flight_requests == 0
                     && pager->requests == NULL && !fake_frame_allocated,
                     "request frame OOM rolls back its preparing key");

    status = pager_request_begin(
        pager, object, 1, PAGER_ACCESS_READ, &failed_request);
    failed += expect(status == NEVA_STATUS_OK && failed_request.created,
                     "request key is reusable after allocation rollback");
    uint64_t cancelled_cookie = failed_request.cookie;
    PagerRequestWaiter* cancelled_waiter = NULL;
    failed += expect(pager_request_waiter_enqueue_blocked(
                         &failed_request, &first_fault_thread,
                         &first_fault_space, USER_MMAP_BASE,
                         PAGER_ACCESS_READ, &cancelled_waiter)
                         == NEVA_STATUS_OK
                     && scheduler_pins == 1
                     && first_fault_space.vm.lifetime_state == 2,
                     "cancellable waiter owns exact lifetime pins");
    failed += expect(first_fault_thread.state == THREAD_BLOCKED
                     && first_fault_thread.wait.reason == BLOCK_REASON_PAGER,
                     "cancellable waiter enters the pager wait state");
    pager_request_snapshot_release(&failed_request);
    PagerRequestWaiter* cancellation = pager_wait_state_cancel(
        &first_fault_thread, 1);
    failed += expect(cancellation == cancelled_waiter
                     && pager_request_waiter_finish_scheduler_cancel(
                            cancellation, NULL) == NEVA_STATUS_OK
                     && first_fault_thread.state == THREAD_READY
                     && first_fault_thread.wait.reason == BLOCK_REASON_NONE
                     && scheduler_pins == 0
                     && first_fault_space.vm.lifetime_state == 1
                     && pager->requests == NULL
                     && pager->in_flight_requests == 0
                     && !fake_frame_allocated
                     && pager_request_fail(
                            pager, cancelled_cookie, NEVA_STATUS_CANCELLED,
                            NULL) == NEVA_STATUS_STALE,
                     "last waiter atomically cancels its request exactly once");

    for (int iteration = 0; iteration < 20; iteration++) {
        PagerRequestSnapshot race_request = { 0 };
        PagerRequestWaiter* race_waiter = NULL;
        failed += expect(pager_request_begin(
                             pager, object, 1, PAGER_ACCESS_READ,
                             &race_request) == NEVA_STATUS_OK
                         && pager_request_waiter_enqueue_blocked(
                                &race_request, &first_fault_thread,
                                &first_fault_space, USER_MMAP_BASE,
                                PAGER_ACCESS_READ, &race_waiter)
                                == NEVA_STATUS_OK,
                         "race waiter enters one scheduler-owned wait");
        uint64_t race_cookie = race_request.cookie;
        pager_request_snapshot_release(&race_request);
        failed += expect(pager_request_fail(
                             pager, race_cookie, NEVA_STATUS_IO, NULL)
                             == NEVA_STATUS_OK,
                         "race request reaches terminal state");
        PagerRequestWaiter* race_completion = NULL;
        failed += expect(pager_request_waiter_take(
                             pager, race_cookie, &race_completion)
                             == NEVA_STATUS_OK
                         && race_completion == race_waiter,
                         "race completion owns the detached waiter");

        PagerWaitRaceContext complete_context = {
            .waiter = race_completion,
            .thread = &first_fault_thread,
            .status = NEVA_STATUS_BUSY,
        };
        PagerWaitRaceContext cancel_context = {
            .thread = &first_fault_thread,
            .status = NEVA_STATUS_BUSY,
        };
        pthread_mutex_lock(&pager_wait_race_lock);
        pager_wait_race_arrivals = 0;
        pager_wait_race_started = 0;
        pthread_mutex_unlock(&pager_wait_race_lock);
        pthread_t complete_thread;
        pthread_t cancel_thread;
        failed += expect(pthread_create(
                             &complete_thread, NULL,
                             pager_wait_complete_worker,
                             &complete_context) == 0
                         && pthread_create(
                                &cancel_thread, NULL,
                                pager_wait_cancel_worker,
                                &cancel_context) == 0,
                         "pager completion race workers start");
        pthread_mutex_lock(&pager_wait_race_lock);
        while (pager_wait_race_arrivals != 2) {
            pthread_cond_wait(
                &pager_wait_race_condition, &pager_wait_race_lock);
        }
        pager_wait_race_started = 1;
        pthread_cond_broadcast(&pager_wait_race_condition);
        pthread_mutex_unlock(&pager_wait_race_lock);
        failed += expect(pthread_join(complete_thread, NULL) == 0
                         && pthread_join(cancel_thread, NULL) == 0,
                         "pager completion race workers join");
        int completion_won = complete_context.status == NEVA_STATUS_OK
            && cancel_context.status == NEVA_STATUS_NOT_FOUND;
        int cancellation_won = complete_context.status == NEVA_STATUS_STALE
            && cancel_context.status == NEVA_STATUS_STALE;
        failed += expect((completion_won || cancellation_won)
                         && first_fault_thread.state == THREAD_READY
                         && first_fault_thread.wait.reason == BLOCK_REASON_NONE
                         && first_fault_space.vm.lifetime_state == 1
                         && scheduler_pins == 0
                         && pager->requests == NULL
                         && pager->in_flight_requests == 0
                         && !fake_frame_allocated,
                         "completion and cancellation race releases one owner");
    }

    PagerRequestSnapshot admission_rollback = { 0 };
    int admission_rollback_blocked = 0;
    failed += expect(pager_request_begin(
                         pager, object, 1, PAGER_ACCESS_READ,
                         &admission_rollback) == NEVA_STATUS_OK,
                     "admission rollback request prepared");
    fail_next_scheduler_pin = 1;
    failed += expect(pager_request_admit_blocked(
                         &admission_rollback, &first_fault_thread,
                         &first_fault_space, USER_MMAP_BASE,
                         PAGER_ACCESS_READ, &admission_rollback_blocked)
                         == NEVA_STATUS_CANCELLED
                     && admission_rollback_blocked == 0
                     && pager->requests == NULL
                     && pager->in_flight_requests == 0
                     && first_fault_space.vm.lifetime_state == 1
                     && scheduler_pins == 0 && !fake_frame_allocated,
                     "failed scheduler admission restores every owner");

    PagerRequestSnapshot delivery_failure = { 0 };
    int delivery_failure_blocked = 0;
    failed += expect(pager_request_begin(
                         pager, object, 1, PAGER_ACCESS_READ,
                         &delivery_failure) == NEVA_STATUS_OK,
                     "delivery failure request prepared");
    fail_next_pager_delivery = NEVA_STATUS_PEER_CLOSED;
    failed += expect(pager_request_admit_blocked(
                         &delivery_failure, &first_fault_thread,
                         &first_fault_space, USER_MMAP_BASE,
                         PAGER_ACCESS_READ, &delivery_failure_blocked)
                         == NEVA_STATUS_OK
                     && delivery_failure_blocked == 0
                     && !pager_delivery_queued
                     && first_fault_thread.state == THREAD_RUNNING
                     && first_fault_thread.wait.reason == BLOCK_REASON_NONE
                     && (first_fault_thread.signals.pending & (1U << SIGBUS))
                     && (first_fault_thread.signals.synchronous
                            & (1U << SIGBUS))
                     && first_fault_space.vm.lifetime_state == 1
                     && scheduler_pins == 0
                     && pager->in_flight_requests == 0
                     && !fake_frame_allocated,
                     "delivery failure reaches synchronous return checkpoint");
    failed += expect(pager->requests == NULL,
                     "delivery failure releases terminal metadata");

    first_fault_thread.signals.pending = 0;
    first_fault_thread.signals.synchronous = 0;
    PagerRequestSnapshot explicit_failure = { 0 };
    int explicit_failure_blocked = 0;
    failed += expect(pager_request_begin(
                         pager, object, 1, PAGER_ACCESS_READ,
                         &explicit_failure) == NEVA_STATUS_OK,
                     "explicit failure request prepared");
    uint64_t explicit_failure_cookie = explicit_failure.cookie;
    failed += expect(pager_request_admit_blocked(
                         &explicit_failure, &first_fault_thread,
                         &first_fault_space, USER_MMAP_BASE,
                         PAGER_ACCESS_READ, &explicit_failure_blocked)
                         == NEVA_STATUS_OK
                     && explicit_failure_blocked == 1,
                     "explicit failure admission blocks after publication");
    complete_pager_delivery(NEVA_STATUS_OK, &pager_thread);
    failed += expect(pager_request_complete_failure(
                         pager, explicit_failure_cookie,
                         NEVA_STATUS_ACCESS_DENIED, &pager_thread)
                         == NEVA_STATUS_INVALID_ARGUMENT
                     && first_fault_thread.state == THREAD_BLOCKED
                     && first_fault_thread.wait.reason == BLOCK_REASON_PAGER
                     && pager->in_flight_requests == 1
                     && fake_frame_allocated && scheduler_pins == 1,
                     "invalid explicit failure preserves the active request");
    status = pager_request_complete_failure(
        pager, explicit_failure_cookie, NEVA_STATUS_IO, &pager_thread);
    failed += expect(status == NEVA_STATUS_OK
                     && first_fault_thread.state == THREAD_READY
                     && first_fault_thread.wait.reason == BLOCK_REASON_NONE
                     && (first_fault_thread.signals.pending & (1U << SIGBUS))
                     && (first_fault_thread.signals.synchronous
                            & (1U << SIGBUS))
                     && first_fault_space.vm.lifetime_state == 1
                     && scheduler_pins == 0
                     && pager->in_flight_requests == 0
                     && !fake_frame_allocated
                     && pager_request_complete_failure(
                            pager, explicit_failure_cookie,
                            NEVA_STATUS_IO, &pager_thread)
                            == NEVA_STATUS_STALE,
                     "explicit failure drains waiters and consumes one cookie");
    failed += expect(pager->requests == NULL,
                     "explicit failure releases terminal request metadata");

    first_fault_thread.signals.pending = 0;
    first_fault_thread.signals.synchronous = 0;
    VmAreaBacking supplied_backing;
    vm_area_backing_init(
        &supplied_backing, object, fake_backing_destroy);
    VmAreaSpec supplied_area = {
        .start = USER_MMAP_BASE,
        .end = USER_MMAP_BASE + USER_PAGE_SIZE,
        .prot = VM_PROT_READ,
        .max_prot = VM_PROT_READ,
        .map_flags = VM_MAP_PRIVATE | VM_MAP_INHERIT,
        .kind = VM_AREA_VM_OBJECT,
        .object = object,
        .accounting = &supplied_backing,
        .backing_offset = USER_PAGE_SIZE,
    };
    failed += expect(vm_area_insert(
                         &first_fault_space.vm.areas, &supplied_area)
                         == NEVA_STATUS_OK,
                     "supply waiter owns an exact object-backed VMA");

    PagerRequestSnapshot supply_rollback = { 0 };
    PagerRequestWaiter* supply_rollback_waiter = NULL;
    failed += expect(pager_request_begin(
                         pager, object, 1, PAGER_ACCESS_READ,
                         &supply_rollback) == NEVA_STATUS_OK
                     && pager_request_waiter_enqueue_blocked(
                            &supply_rollback, &first_fault_thread,
                            &first_fault_space, USER_MMAP_BASE,
                            PAGER_ACCESS_READ, &supply_rollback_waiter)
                            == NEVA_STATUS_OK
                     && pager_request_publish(&supply_rollback)
                            == NEVA_STATUS_OK,
                     "supply rollback request reaches pager delivery");
    complete_pager_delivery(NEVA_STATUS_OK, &pager_thread);
    mapping = frame_grant_map(supply_rollback.grant, &pager_thread);
    failed += expect(mapping >= (int64_t)USER_MMAP_BASE,
                     "rollback grant maps for pager fill");
    fail_next_map = 1;
    status = pager_request_complete_supply(
        pager, supply_rollback.cookie, supply_rollback.grant,
        USER_PAGE_SIZE, &pager_thread);
    pager_request_snapshot_release(&supply_rollback);
    failed += expect(status == NEVA_STATUS_NO_MEMORY
                     && first_fault_thread.state == THREAD_READY
                     && (first_fault_thread.signals.pending & (1U << SIGBUS))
                     && pager->resident_pages == 0
                     && object->resident_pages == 0
                     && pager->in_flight_requests == 0
                     && pager->requests == NULL
                     && mapped_address == 0 && !fake_frame_allocated
                     && scheduler_pins == 0,
                     "failed supply restores PTE, frame, request, and pins");

    first_fault_thread.signals.pending = 0;
    first_fault_thread.signals.synchronous = 0;
    PagerRequestSnapshot supplied = { 0 };
    PagerRequestWaiter* supplied_waiter = NULL;
    failed += expect(pager_request_begin(
                         pager, object, 1, PAGER_ACCESS_READ, &supplied)
                         == NEVA_STATUS_OK
                     && pager_request_waiter_enqueue_blocked(
                            &supplied, &first_fault_thread,
                            &first_fault_space, USER_MMAP_BASE,
                            PAGER_ACCESS_READ, &supplied_waiter)
                            == NEVA_STATUS_OK
                     && pager_request_publish(&supplied) == NEVA_STATUS_OK,
                     "successful supply request reaches pager delivery");
    complete_pager_delivery(NEVA_STATUS_OK, &pager_thread);
    mapping = frame_grant_map(supplied.grant, &pager_thread);
    if (mapping >= (int64_t)USER_MMAP_BASE) {
        memset(fake_frame, 0x5A, 32);
    }
    status = pager_request_complete_supply(
        pager, supplied.cookie, supplied.grant, 32, &pager_thread);
    pager_request_snapshot_release(&supplied);
    pager_object_get_info(pager, &pager_info);
    NevaVmObjectInfoV1 object_info = { 0 };
    vm_object_get_info(object, &object_info);
    int tail_zero = 1;
    for (size_t index = 32; index < sizeof(fake_frame); index++) {
        if (fake_frame[index] != 0) tail_zero = 0;
    }
    uintptr_t cached_physical = 0;
    uint64_t cached_generation = 0;
    NevaStatus cache_status = vm_object_resident_acquire(
        object, 1, &cached_physical, &cached_generation);
    failed += expect(status == NEVA_STATUS_OK
                     && first_fault_thread.state == THREAD_READY
                     && first_fault_thread.wait.reason == BLOCK_REASON_NONE
                     && first_fault_thread.signals.pending == 0
                     && pager_info.resident_pages == 1
                     && pager_info.in_flight_requests == 0
                     && object_info.resident_pages == 1
                     && mapped_address == USER_MMAP_BASE
                     && fake_frame_references == 3
                     && fake_frame_pins == 0 && tail_zero
                     && cache_status == NEVA_STATUS_OK
                     && cached_physical == (uintptr_t)fake_frame
                     && cached_generation == object->generation
                     && pager->requests == NULL && scheduler_pins == 0,
                     "successful supply publishes cache owner and wakes cleanly");
    if (cached_physical != 0) (void)pmm_frame_release(cached_physical);
    PagerRequestSnapshot resident_duplicate = { 0 };
    failed += expect(pager_request_begin(
                         pager, object, 1, PAGER_ACCESS_READ,
                         &resident_duplicate) == NEVA_STATUS_ALREADY_EXISTS
                     && resident_duplicate.request == NULL
                     && pager->requests == NULL
                     && pager->in_flight_requests == 0,
                     "pager_request_begin rejects pages already resident in the VMO");
    uint64_t evicted_pages = 0;
    failed += expect(vm_object_invalidate_clean(
                         object, USER_PAGE_SIZE, USER_PAGE_SIZE,
                         object->generation + 1U, &evicted_pages)
                         == NEVA_STATUS_STALE
                     && vm_object_invalidate_clean(
                            object, USER_PAGE_SIZE + 1U, USER_PAGE_SIZE,
                            object->generation, &evicted_pages)
                            == NEVA_STATUS_INVALID_ARGUMENT
                     && vm_object_invalidate_clean(
                            object, USER_PAGE_SIZE, USER_PAGE_SIZE,
                            object->generation, &evicted_pages)
                            == NEVA_STATUS_BUSY
                     && evicted_pages == 0
                     && object->resident_pages == 1
                     && pager->resident_pages == 1
                     && fake_frame_references == 2,
                     "stale, malformed, and mapped invalidation preserve cache");
    failed += expect(mmu_unmap_page(
                         &first_fault_space, USER_MMAP_BASE)
                         == (uintptr_t)fake_frame
                     && vm_area_remove(
                            &first_fault_space.vm.areas, USER_MMAP_BASE,
                            USER_MMAP_BASE + USER_PAGE_SIZE)
                            == NEVA_STATUS_OK
                     && fake_frame_references == 1,
                     "resident mapping teardown preserves only cache owner");
    fake_frame_pins = 1;
    failed += expect(vm_object_invalidate_clean(
                         object, USER_PAGE_SIZE, USER_PAGE_SIZE,
                         object->generation, &evicted_pages)
                         == NEVA_STATUS_BUSY
                     && object->resident_pages == 1
                     && pager->resident_pages == 1
                     && fake_frame_allocated,
                     "pinned clean frame remains non-evictable");
    fake_frame_pins = 0;
    failed += expect(vm_object_invalidate_clean(
                         object, USER_PAGE_SIZE, USER_PAGE_SIZE,
                         object->generation, &evicted_pages)
                         == NEVA_STATUS_OK
                     && evicted_pages == 1
                     && object->resident_pages == 0
                     && pager->resident_pages == 0
                     && !fake_frame_allocated,
                     "unused clean invalidation releases frame and charges");
    evicted_pages = 0;
    failed += expect(vm_object_invalidate_clean(
                         object, USER_PAGE_SIZE, USER_PAGE_SIZE,
                         object->generation, &evicted_pages)
                         == NEVA_STATUS_OK
                     && evicted_pages == 0,
                     "clean invalidation is idempotent after eviction");
    PagerRequestSnapshot invalidation_request = { 0 };
    failed += expect(pager_request_begin(
                         pager, object, 1, PAGER_ACCESS_READ,
                         &invalidation_request) == NEVA_STATUS_OK
                     && vm_object_invalidate_clean(
                            object, USER_PAGE_SIZE, USER_PAGE_SIZE,
                            object->generation, &evicted_pages)
                            == NEVA_STATUS_BUSY
                     && evicted_pages == 0
                     && pager->in_flight_requests == 1
                     && fake_frame_allocated,
                     "live pager request excludes clean invalidation");
    failed += expect(pager_request_complete_failure(
                         pager, invalidation_request.cookie,
                         NEVA_STATUS_CANCELLED, NULL) == NEVA_STATUS_OK,
                     "invalidation exclusion request tears down cleanly");
    pager_request_snapshot_release(&invalidation_request);
    failed += expect(pager->in_flight_requests == 0
                     && pager->requests == NULL && !fake_frame_allocated,
                     "request exclusion restores the eviction baseline");

    evicted_pages = 0;
    failed += expect(vm_object_truncate(
                         object, USER_PAGE_SIZE, USER_PAGE_SIZE,
                         USER_PAGE_SIZE, object->generation, &evicted_pages)
                         == NEVA_STATUS_ACCESS_DENIED
                     && object->generation == 1
                     && object->size_bytes == 2 * USER_PAGE_SIZE,
                     "non-resizable VMO rejects truncate without mutation");

    object_release(&object->base);
    failed += expect(!fake_frame_allocated
                     && pager->resident_pages == 0,
                     "last VMO release drops cache frame and Pager charge");

    NevaPagerVmObjectCreateV1 truncate_create = request;
    truncate_create.flags = VM_OBJECT_FLAG_RESIZABLE
        | VM_OBJECT_FLAG_EXECUTABLE;
    truncate_create.max_prot = VM_PROT_READ | VM_PROT_EXEC;
    truncate_create.stable_object_id++;
    truncate_create.size_bytes = 3 * USER_PAGE_SIZE;
    VmObject* truncate_object = vm_object_create_pager(
        pager, &truncate_create, &status);
    failed += expect(truncate_object != NULL && status == NEVA_STATUS_OK,
                     "resizable pager VMO created for truncate");
    if (!truncate_object) return 1;
    object_acquire(&truncate_object->base);

    first_fault_thread.signals.pending = 0;
    first_fault_thread.signals.synchronous = 0;
    VmAreaBacking truncate_backing;
    vm_area_backing_init(
        &truncate_backing, truncate_object, fake_backing_destroy);
    VmAreaSpec truncate_area = {
        .start = USER_MMAP_BASE,
        .end = USER_MMAP_BASE + USER_PAGE_SIZE,
        .prot = VM_PROT_READ | VM_PROT_EXEC,
        .max_prot = VM_PROT_READ | VM_PROT_EXEC,
        .map_flags = VM_MAP_PRIVATE | VM_MAP_INHERIT,
        .kind = VM_AREA_VM_OBJECT,
        .object = truncate_object,
        .accounting = &truncate_backing,
        .backing_offset = 2 * USER_PAGE_SIZE,
    };
    failed += expect(vm_area_insert(
                         &first_fault_space.vm.areas, &truncate_area)
                         == NEVA_STATUS_OK,
                     "truncate target owns a mapped suffix VMA");

    PagerRequestSnapshot truncate_supply = { 0 };
    PagerRequestWaiter* truncate_supply_waiter = NULL;
    failed += expect(pager_request_begin(
                         pager, truncate_object, 2, PAGER_ACCESS_EXECUTE,
                         &truncate_supply) == NEVA_STATUS_OK
                     && pager_request_waiter_enqueue_blocked(
                            &truncate_supply, &first_fault_thread,
                            &first_fault_space, USER_MMAP_BASE,
                            PAGER_ACCESS_EXECUTE, &truncate_supply_waiter)
                            == NEVA_STATUS_OK
                     && pager_request_publish(&truncate_supply)
                            == NEVA_STATUS_OK,
                     "truncate suffix reaches pager supply");
    complete_pager_delivery(NEVA_STATUS_OK, &pager_thread);
    mapping = frame_grant_map(truncate_supply.grant, &pager_thread);
    status = mapping >= (int64_t)USER_MMAP_BASE
        ? pager_request_complete_supply(
              pager, truncate_supply.cookie, truncate_supply.grant,
              USER_PAGE_SIZE, &pager_thread)
        : NEVA_STATUS_BAD_STATE;
    pager_request_snapshot_release(&truncate_supply);
    failed += expect(status == NEVA_STATUS_OK
                     && mapped_address == USER_MMAP_BASE
                     && truncate_object->resident_pages == 1
                     && pager->resident_pages == 1
                     && fake_frame_references == 2
                     && instruction_syncs == 1,
                     "executable supply synchronizes and maps the suffix RX");

    truncate_threads[0] = &first_fault_thread;
    evicted_pages = 0;
    failed += expect(vm_object_truncate(
                         truncate_object, 2 * USER_PAGE_SIZE,
                         USER_PAGE_SIZE, 2 * USER_PAGE_SIZE,
                         truncate_object->generation + 1U, &evicted_pages)
                         == NEVA_STATUS_STALE
                     && vm_object_truncate(
                            truncate_object, USER_PAGE_SIZE, USER_PAGE_SIZE,
                            2 * USER_PAGE_SIZE,
                            truncate_object->generation, &evicted_pages)
                            == NEVA_STATUS_INVALID_ARGUMENT
                     && mapped_address == USER_MMAP_BASE
                     && truncate_object->generation == 1
                     && truncate_object->resident_pages == 1,
                     "stale and malformed truncate preserve the suffix");
    fake_frame_pins = 1;
    failed += expect(vm_object_truncate(
                         truncate_object, 2 * USER_PAGE_SIZE,
                         USER_PAGE_SIZE, 2 * USER_PAGE_SIZE,
                         truncate_object->generation, &evicted_pages)
                         == NEVA_STATUS_BUSY
                     && mapped_address == USER_MMAP_BASE
                     && truncate_object->generation == 1
                     && truncate_object->resident_pages == 1
                     && pager->resident_pages == 1,
                     "pinned suffix makes the complete truncate busy");
    fake_frame_pins = 0;
    failed += expect(vm_object_truncate(
                         truncate_object, 2 * USER_PAGE_SIZE,
                         USER_PAGE_SIZE, 2 * USER_PAGE_SIZE,
                         truncate_object->generation, &evicted_pages)
                         == NEVA_STATUS_OK
                     && evicted_pages == 1
                     && truncate_object->generation == 2
                     && truncate_object->size_bytes == 2 * USER_PAGE_SIZE
                     && truncate_object->resident_pages == 0
                     && pager->resident_pages == 0
                     && mapped_address == 0 && !fake_frame_allocated,
                     "truncate unmaps and evicts the exact removed suffix");

    PagerRequestSnapshot truncate_request = { 0 };
    PagerRequestWaiter* truncate_waiter = NULL;
    failed += expect(pager_request_begin(
                         pager, truncate_object, 1, PAGER_ACCESS_READ,
                         &truncate_request) == NEVA_STATUS_OK
                     && pager_request_waiter_enqueue_blocked(
                            &truncate_request, &first_fault_thread,
                            &first_fault_space, USER_MMAP_BASE,
                            PAGER_ACCESS_READ, &truncate_waiter)
                            == NEVA_STATUS_OK
                     && pager_request_publish(&truncate_request)
                            == NEVA_STATUS_OK,
                     "beyond-EOF truncate request is active");
    evicted_pages = 0;
    failed += expect(vm_object_truncate(
                         truncate_object, USER_PAGE_SIZE, USER_PAGE_SIZE,
                         USER_PAGE_SIZE, truncate_object->generation,
                         &evicted_pages) == NEVA_STATUS_OK
                     && evicted_pages == 0
                     && truncate_object->generation == 3
                     && truncate_object->size_bytes == USER_PAGE_SIZE
                     && pager->in_flight_requests == 0
                     && first_fault_thread.state == THREAD_READY
                     && first_fault_thread.wait.reason == BLOCK_REASON_NONE
                     && (first_fault_thread.signals.pending & (1U << SIGBUS))
                     && !fake_frame_allocated,
                     "truncate terminally drains a removed-page request");
    pager_request_snapshot_release(&truncate_request);
    failed += expect(pager->requests == NULL && scheduler_pins == 0,
                     "truncate request cancellation releases every owner");
    truncate_threads[0] = NULL;
    failed += expect(vm_area_remove(
                         &first_fault_space.vm.areas, USER_MMAP_BASE,
                         USER_MMAP_BASE + USER_PAGE_SIZE) == NEVA_STATUS_OK,
                     "truncate test VMA tears down cleanly");
    object_release(&truncate_object->base);
    failed += expect(pager->resident_pages == 0 && !fake_frame_allocated,
                     "truncate VMO destruction preserves cache baseline");

    truncate_create.stable_object_id++;
    truncate_create.size_bytes = 2 * USER_PAGE_SIZE;
    VmObject* retained_request_object = vm_object_create_pager(
        pager, &truncate_create, &status);
    failed += expect(retained_request_object != NULL
                     && status == NEVA_STATUS_OK,
                     "prefix-request truncate VMO created");
    if (!retained_request_object) return 1;
    object_acquire(&retained_request_object->base);
    first_fault_thread.signals.pending = 0;
    first_fault_thread.signals.synchronous = 0;
    PagerRequestSnapshot retained_request = { 0 };
    PagerRequestWaiter* retained_waiter = NULL;
    failed += expect(pager_request_begin(
                         pager, retained_request_object, 0,
                         PAGER_ACCESS_READ, &retained_request)
                         == NEVA_STATUS_OK
                     && pager_request_waiter_enqueue_blocked(
                            &retained_request, &first_fault_thread,
                            &first_fault_space, USER_MMAP_BASE,
                            PAGER_ACCESS_READ, &retained_waiter)
                            == NEVA_STATUS_OK
                     && pager_request_publish(&retained_request)
                            == NEVA_STATUS_OK,
                     "surviving-prefix request is active before truncate");
    truncate_threads[0] = &first_fault_thread;
    evicted_pages = 0;
    failed += expect(vm_object_truncate(
                         retained_request_object, USER_PAGE_SIZE,
                         USER_PAGE_SIZE, USER_PAGE_SIZE,
                         retained_request_object->generation,
                         &evicted_pages) == NEVA_STATUS_OK
                     && retained_request_object->generation == 2
                     && retained_request.request->state
                            == PAGER_REQUEST_STATE_ACTIVE
                     && retained_request.request->object_generation == 2
                     && retained_request.grant->object_generation == 2
                     && retained_waiter->object_generation == 2
                     && pager->in_flight_requests == 1
                     && first_fault_thread.state == THREAD_BLOCKED,
                     "truncate retags a surviving-prefix request atomically");
    truncate_threads[0] = NULL;
    failed += expect(pager_request_complete_failure(
                         pager, retained_request.cookie,
                         NEVA_STATUS_IO, NULL) == NEVA_STATUS_OK,
                     "retagged prefix request remains terminally completable");
    pager_request_snapshot_release(&retained_request);
    failed += expect(pager->requests == NULL
                     && pager->in_flight_requests == 0
                     && scheduler_pins == 0 && !fake_frame_allocated,
                     "retagged request teardown restores every baseline");
    object_release(&retained_request_object->base);

    object_release(&pager->base);
    object_release(&port);
    object_release(&domain);

    if (failed != 0) return 1;
    puts("frame_grant_test: PASS");
    return 0;
}
