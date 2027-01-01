#include "vm_object.h"
#include "pager_object.h"
#include "thread.h"
#include "event.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern NevaStatus vm_object_resize_pager_grow(VmObject* object,
                                              NevaThread* caller,
                                              uint64_t new_size);

void event_capability_removed(NevaEvent* event, uint32_t holder_pid) {
    (void)event;
    (void)holder_pid;
}

// Include real capability rights/table + vm_writeback.c & pager_request.c to
// test pager-VMO resize capability gating, multi-batch msync, concurrent
// writeback abort safety, and pager-death fault waiter wakeup directly!
#include "../../core/cap/global.c"
#include "../../core/cap/rights.c"
#include "../../core/cap/lifecycle.c"
#include "../../core/cap/table.c"
#include "../../core/vm_writeback.c"
#include "../../core/pager_request.c"

typedef struct {
    NevaPagerFaultV1 fault;
    ServiceKernelCallCompletion completion;
    void* context;
    uint64_t frame_id;
} TestQueuedPagerCall;

static TestQueuedPagerCall g_queued_calls[32];
static uint32_t g_queued_call_count;
static uint32_t g_max_concurrent_calls;
static uint32_t g_total_writebacks_enqueued;
static uint64_t g_next_frame_id = 100ULL;
static uint32_t g_woken_waiters;
static NevaStatus g_last_waiter_status;
static uint32_t g_last_event_completed;
static NevaStatus g_last_event_status;
static uintptr_t g_fake_phys_base = 0x70000000ULL;
static PagerObject* g_abort_on_enqueue_pager;
static NevaStatus g_abort_on_enqueue_status = NEVA_STATUS_OK;
static uint32_t g_abort_on_enqueue_hits;

void* physical_to_kernel(uintptr_t paddr) { return (void*)paddr; }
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

void* kmalloc(size_t size) { return calloc(1, size); }
void kfree(void* pointer) { free(pointer); }

int copy_to_rpc(const NevaMessage* message, uintptr_t destination,
                const void* source, size_t size) {
    (void)message; (void)destination; (void)source; (void)size;
    return -1;
}

static void fake_event_destroy(NevaObject* obj) { kfree(obj); }
static const INevaObjectVTable g_fake_ev_vtable = { .destroy = fake_event_destroy };

NevaEvent* event_create(uint64_t initial, uint64_t maximum) {
    (void)initial; (void)maximum;
    NevaEvent* ev = (NevaEvent*)kmalloc(sizeof(*ev));
    if (ev) object_init_typed(&ev->base, &g_fake_ev_vtable, NEVA_OBJECT_EVENT);
    return ev;
}

NevaStatus event_complete(NevaEvent* event, NevaStatus status) {
    if (!event) return NEVA_STATUS_INVALID_ARGUMENT;
    event->completed = 1U;
    event->completion_status = status;
    g_last_event_completed++;
    g_last_event_status = status;
    return NEVA_STATUS_OK;
}

NevaStatus event_wait(NevaEvent* event, NevaThread* thread,
                      uint64_t deadline_ns, uint32_t flags,
                      TrapFrame* frame, int* blocked_out) {
    (void)thread; (void)deadline_ns; (void)flags; (void)frame;
    if (blocked_out) *blocked_out = event && !event->completed ? 1 : 0;
    return event && event->completed
        ? event->completion_status : NEVA_STATUS_OK;
}

static void fake_grant_destroy(NevaObject* obj) { kfree(obj); }
static const INevaObjectVTable g_fake_grant_vt = { .destroy = fake_grant_destroy };

FrameGrant* frame_grant_create(PagerObject* pager, VmObject* object,
                               uint64_t cookie, uint64_t gen,
                               uint64_t page_index, NevaStatus* status_out) {
    FrameGrant* g = (FrameGrant*)kmalloc(sizeof(*g));
    if (!g) {
        if (status_out) *status_out = NEVA_STATUS_NO_MEMORY;
        return NULL;
    }
    object_init_typed(&g->base, &g_fake_grant_vt, NEVA_OBJECT_FRAME_GRANT);
    g->pager = pager;
    g->vm_object = object;
    g->fault_cookie = cookie;
    g->object_generation = gen;
    g->page_index = page_index;
    g->frame_id = g_next_frame_id++;
    g->physical_address = g_fake_phys_base;
    g_fake_phys_base += USER_PAGE_SIZE;
    if (status_out) *status_out = NEVA_STATUS_OK;
    return g;
}

FrameGrant* frame_grant_create_resident(PagerObject* pager, VmObject* object,
                                        uint64_t cookie, uint64_t gen,
                                        uint64_t page_index, uintptr_t phys,
                                        NevaStatus* status_out) {
    FrameGrant* g = frame_grant_create(
        pager, object, cookie, gen, page_index, status_out);
    if (g) g->physical_address = phys;
    return g;
}

uint32_t frame_grant_mapped_process_id(FrameGrant* grant) {
    (void)grant; return 0U;
}
int frame_grant_is_terminal(FrameGrant* grant) {
    return grant && grant->terminal != 0U;
}
NevaStatus frame_grant_revoke(FrameGrant* grant, NevaThread* thread,
                              NevaStatus status) {
    (void)thread; (void)status;
    if (grant) grant->terminal = 1U;
    return NEVA_STATUS_OK;
}
NevaStatus frame_grant_take_frame(FrameGrant* grant, NevaThread* thread,
                                  uintptr_t* phys_out) {
    (void)thread;
    if (!grant || !phys_out) return NEVA_STATUS_INVALID_ARGUMENT;
    *phys_out = grant->physical_address;
    grant->terminal = 1U;
    return NEVA_STATUS_OK;
}

NevaStatus vm_object_space_set_collect(VmObject* object,
                                       VmObjectSpaceSet* set) {
    set->spaces = set->inline_spaces;
    set->count = 0U;
    set->rmap_generation = object->rmap_generation;
    return NEVA_STATUS_OK;
}
void vm_object_space_set_release(VmObjectSpaceSet* set) {
    set->spaces = NULL; set->count = 0U;
}
NevaStatus vm_address_pin(VmAddressState* state) { (void)state; return NEVA_STATUS_OK; }
void vm_address_unpin(VmAddressState* state) { (void)state; }
uint64_t vm_address_lock(VmAddressState* state) { (void)state; return 0ULL; }
void vm_address_unlock(VmAddressState* state, uint64_t s) { (void)state; (void)s; }
const VmArea* vm_area_find(const VmAreaMap* map, uintptr_t address) {
    for (const VmArea* a = map->head; a; a = a->next) {
        if (address >= a->start && address < a->end) return a;
    }
    return NULL;
}
NevaStatus vm_area_backing_acquire(VmAreaBacking* b) {
    if (!b) return NEVA_STATUS_INVALID_ARGUMENT;
    b->references++;
    return NEVA_STATUS_OK;
}
void vm_area_backing_release(VmAreaBacking* b) {
    if (b && b->references > 0) b->references--;
}
void vm_area_backing_reap_deferred(void) {}
uintptr_t vm_retained_find(const VmAddressState* s, uintptr_t va) {
    (void)s; (void)va; return 0U;
}
uintptr_t mmu_get_physical(AddressSpace* as, uintptr_t va) {
    (void)as; (void)va; return 0U;
}
int mmu_prepare_user_tables(AddressSpace* as, uintptr_t s, uintptr_t e) {
    (void)as; (void)s; (void)e; return 0;
}
int mmu_map_page(AddressSpace* as, uintptr_t va, uintptr_t pa, uint64_t fl) {
    (void)as; (void)va; (void)pa; (void)fl; return 0;
}
int mmu_remap_page(AddressSpace* as, uintptr_t va, uint64_t fl) {
    (void)as; (void)va; (void)fl; return 0;
}
uintptr_t mmu_unmap_page(AddressSpace* as, uintptr_t va) {
    (void)as; (void)va; return 0U;
}
void mmu_unmap_range(AddressSpace* as, uintptr_t s, uintptr_t e) {
    (void)as; (void)s; (void)e;
}
void mmu_prune_empty_user_tables(AddressSpace* as, uintptr_t s, uintptr_t e) {
    (void)as; (void)s; (void)e;
}
void mmu_sync_instruction_page(uintptr_t pa) { (void)pa; }
NevaStatus scheduler_thread_acquire(NevaThread* t) { (void)t; return NEVA_STATUS_OK; }
void scheduler_thread_release(NevaThread* t) { (void)t; }
NevaThread* scheduler_find_by_pid(uint32_t pid) { (void)pid; return NULL; }
NevaStatus scheduler_pager_wait_begin(PagerRequestWaiter* w) {
    (void)w; return NEVA_STATUS_OK;
}
NevaStatus scheduler_pager_wait_complete(PagerRequestWaiter* w,
                                         NevaStatus status) {
    (void)w;
    g_woken_waiters++;
    g_last_waiter_status = status;
    return NEVA_STATUS_OK;
}
int scheduler_commit_current_block(NevaThread* t) { (void)t; return 1; }
void scheduler_cancel_current_block(NevaThread* t) { (void)t; }
void pager_dependency_release(NevaThread* t) { (void)t; }

NevaStatus service_port_enqueue_pager_fault(
        NevaObject* port, uint32_t generation, const NevaPagerFaultV1* fault,
        NevaObject* grant, ServiceKernelCallCompletion completion, void* ctx) {
    (void)port; (void)generation;
    if (g_abort_on_enqueue_pager && fault->request == PAGER_REQUEST_WRITEBACK) {
        // Simulate concurrent/synchronous pager retirement freeing all other
        // active PagerWritebackRecords and their FrameGrants mid-loop (MF-1).
        PagerObject* dead = g_abort_on_enqueue_pager;
        NevaStatus err = g_abort_on_enqueue_status;
        g_abort_on_enqueue_pager = NULL;
        g_abort_on_enqueue_hits++;
        // Touch grant before aborting to prove caller retains a live ref.
        (void)((FrameGrant*)grant)->frame_id;
        pager_writeback_abort_all(dead, err, NULL);
        return err;
    }
    if (g_queued_call_count >= 32U) return NEVA_STATUS_LIMIT_REACHED;
    g_queued_calls[g_queued_call_count++] = (TestQueuedPagerCall){
        .fault = *fault,
        .completion = completion,
        .context = ctx,
        .frame_id = grant ? ((FrameGrant*)grant)->frame_id : 0ULL,
    };
    if (g_queued_call_count > g_max_concurrent_calls) {
        g_max_concurrent_calls = g_queued_call_count;
    }
    if (fault->request == PAGER_REQUEST_WRITEBACK) {
        g_total_writebacks_enqueued++;
    }
    return NEVA_STATUS_OK;
}

NevaStatus service_port_cancel_pager_fault(NevaObject* port, uint64_t cookie) {
    (void)port; (void)cookie;
    return NEVA_STATUS_OK;
}

static int expect(int condition, const char* name) {
    if (condition) return 0;
    printf("FAIL: %s\n", name);
    return 1;
}

static int test_resident_scaling(void) {
    int failed = 0;
    const uint64_t pages = 512;
    VmObject* obj = vm_object_create_anonymous(
        pages * USER_PAGE_SIZE, VM_PROT_READ | VM_PROT_WRITE,
        VM_OBJECT_FLAG_RESIZABLE);
    failed += expect(obj != NULL, "scaling object created");
    if (!obj) return failed;

    for (uint64_t i = 0; i < pages; i++) {
        VmObjectResidentPage* node = (VmObjectResidentPage*)kmalloc(
            sizeof(VmObjectResidentPage));
        failed += expect(node != NULL, "scaling node alloc");
        if (!node) break;
        node->physical_address = (uintptr_t)((0x10000ULL + i) * USER_PAGE_SIZE);
        node->object_generation = obj->generation;
        node->page_index = i;
        vm_object_resident_insert_locked(obj, node);
        obj->resident_pages++;
    }
    for (uint64_t i = 0; i < pages; i++) {
        VmObjectResidentPage* found = vm_object_resident_find_locked(
            obj, obj->generation, i);
        failed += expect(
            found != NULL
                && found->physical_address
                       == (uintptr_t)((0x10000ULL + i) * USER_PAGE_SIZE),
            "scaling resident lookup");
    }
    failed += expect(
        vm_object_resident_find_locked(obj, obj->generation, pages) == NULL,
        "scaling resident miss");
    failed += expect(vm_object_resize_anonymous(obj, (pages / 2) * USER_PAGE_SIZE)
                         == NEVA_STATUS_OK,
                     "scaling shrink unlinks upper half");
    failed += expect(obj->resident_pages == pages / 2,
                     "scaling resident count after shrink");
    for (uint64_t i = 0; i < pages / 2; i++) {
        failed += expect(
            vm_object_resident_find_locked(obj, obj->generation, i) != NULL,
            "scaling lower half retained");
    }
    for (uint64_t i = pages / 2; i < pages; i++) {
        failed += expect(
            vm_object_resident_find_locked(obj, obj->generation, i) == NULL,
            "scaling upper half removed");
    }
    obj->base.vtable->destroy(&obj->base);
    return failed;
}

static int test_prefill_validation(void) {
    int failed = 0;
    NevaVmObjectPrefillV1 valid_one = {
        .magic = NEVA_VM_OBJECT_PREFILL_MAGIC,
        .version = NEVA_PAGER_ABI_VERSION,
        .size = sizeof(valid_one),
        .pager_handle = 3U,
        .flags = 0U,
        .expected_generation = 1ULL,
        .start_page_index = 0ULL,
        .user_buffer = 0x100000ULL,
        .byte_length = USER_PAGE_SIZE,
    };
    failed += expect(vm_object_validate_prefill(&valid_one) == NEVA_STATUS_OK,
                     "prefill accepts 1 page");

    NevaVmObjectPrefillV1 valid_max = valid_one;
    valid_max.byte_length = (uint64_t)NEVA_VM_OBJECT_PREFILL_MAX_PAGES
        * USER_PAGE_SIZE;
    failed += expect(vm_object_validate_prefill(&valid_max) == NEVA_STATUS_OK,
                     "prefill accepts max pages");

    NevaVmObjectPrefillV1 bad_magic = valid_one;
    bad_magic.magic = 0U;
    failed += expect(vm_object_validate_prefill(&bad_magic)
                         == NEVA_STATUS_INVALID_ARGUMENT,
                     "prefill rejects invalid magic");

    NevaVmObjectPrefillV1 zero_len = valid_one;
    zero_len.byte_length = 0U;
    failed += expect(vm_object_validate_prefill(&zero_len)
                         == NEVA_STATUS_INVALID_ARGUMENT,
                     "prefill rejects zero length");

    NevaVmObjectPrefillV1 too_long = valid_one;
    too_long.byte_length = ((uint64_t)NEVA_VM_OBJECT_PREFILL_MAX_PAGES + 1ULL)
        * USER_PAGE_SIZE;
    failed += expect(vm_object_validate_prefill(&too_long)
                         == NEVA_STATUS_INVALID_ARGUMENT,
                     "prefill rejects >max pages");

    NevaVmObjectPrefillV1 bad_handle = valid_one;
    bad_handle.pager_handle = NEVA_INVALID_HANDLE;
    failed += expect(vm_object_validate_prefill(&bad_handle)
                         == NEVA_STATUS_INVALID_ARGUMENT,
                     "prefill rejects invalid pager handle");

    NevaVmObjectPrefillV1 overflow_buf = valid_one;
    overflow_buf.user_buffer = UINT64_MAX - 1024ULL;
    overflow_buf.byte_length = USER_PAGE_SIZE;
    failed += expect(vm_object_validate_prefill(&overflow_buf)
                         == NEVA_STATUS_INVALID_ARGUMENT,
                     "prefill rejects overflowing user buffer");
    return failed;
}

static int test_seal_and_revoke(void) {
    int failed = 0;
    VmObject* obj = vm_object_create_anonymous(
        2 * USER_PAGE_SIZE, VM_PROT_READ | VM_PROT_WRITE,
        VM_OBJECT_FLAG_RESIZABLE);
    failed += expect(obj != NULL, "seal/revoke object created");
    if (!obj) return failed;

    NevaThread fake_caller = { 0 };
    NevaMessage seal_query = {
        .method = VM_OBJECT_RPC_SEAL,
        .arg0 = 0,
        .caller = &fake_caller,
    };
    failed += expect(obj->base.vtable->rpc(&obj->base, &seal_query) == 0ULL,
                     "initial seals are zero");

    // Reject unknown seal bit.
    NevaMessage bad_seal = {
        .method = VM_OBJECT_RPC_SEAL,
        .arg0 = 1U << 16,
        .caller = &fake_caller,
    };
    failed += expect((NevaStatus)(int64_t)obj->base.vtable->rpc(
                         &obj->base, &bad_seal)
                         == NEVA_STATUS_INVALID_ARGUMENT,
                     "unknown seal bit rejected");

    // Seal shrink: shrink denied, grow still allowed.
    NevaMessage add_shrink = {
        .method = VM_OBJECT_RPC_SEAL,
        .arg0 = VM_OBJECT_SEAL_SHRINK,
        .caller = &fake_caller,
    };
    failed += expect(obj->base.vtable->rpc(&obj->base, &add_shrink)
                         == VM_OBJECT_SEAL_SHRINK,
                     "VM_OBJECT_SEAL_SHRINK applied");
    failed += expect(vm_object_resize_anonymous(obj, USER_PAGE_SIZE)
                         == NEVA_STATUS_ACCESS_DENIED,
                     "shrink blocked by VM_OBJECT_SEAL_SHRINK");
    failed += expect(vm_object_resize_anonymous(obj, 3 * USER_PAGE_SIZE)
                         == NEVA_STATUS_OK,
                     "grow permitted with only shrink seal");

    // Seal grow + write + seal: further seals and resizes denied.
    NevaMessage add_rest = {
        .method = VM_OBJECT_RPC_SEAL,
        .arg0 = VM_OBJECT_SEAL_GROW | VM_OBJECT_SEAL_WRITE
                | VM_OBJECT_SEAL_SEAL,
        .caller = &fake_caller,
    };
    failed += expect(obj->base.vtable->rpc(&obj->base, &add_rest)
                         == VM_OBJECT_SEAL_MASK,
                     "remaining seals applied via RPC");
    failed += expect(vm_object_resize_anonymous(obj, 4 * USER_PAGE_SIZE)
                         == NEVA_STATUS_ACCESS_DENIED,
                     "grow blocked by VM_OBJECT_SEAL_GROW");
    NevaMessage add_after_seal = {
        .method = VM_OBJECT_RPC_SEAL,
        .arg0 = VM_OBJECT_SEAL_WRITE,
        .caller = &fake_caller,
    };
    failed += expect((NevaStatus)(int64_t)obj->base.vtable->rpc(
                         &obj->base, &add_after_seal)
                         == NEVA_STATUS_ACCESS_DENIED,
                     "VM_OBJECT_SEAL_SEAL blocks further seal mutations");

    NevaVmObjectInfoV1 info = { 0 };
    vm_object_get_info(obj, &info);
    failed += expect((info.flags & (VM_OBJECT_FLAG_SEAL_SEAL
                                    | VM_OBJECT_FLAG_SEAL_SHRINK
                                    | VM_OBJECT_FLAG_SEAL_GROW
                                    | VM_OBJECT_FLAG_SEAL_WRITE))
                         == (VM_OBJECT_FLAG_SEAL_SEAL
                             | VM_OBJECT_FLAG_SEAL_SHRINK
                             | VM_OBJECT_FLAG_SEAL_GROW
                             | VM_OBJECT_FLAG_SEAL_WRITE),
                     "query reports all seal status flags");
    failed += expect((info.flags & VM_OBJECT_FLAG_REVOKED) == 0,
                     "not revoked prior to VM_OBJECT_RPC_REVOKE");

    // Revoke VMO via RPC: marks revoked, increments generation, rejects resize/seal.
    uint64_t prev_gen = info.generation;
    NevaMessage revoke_bad = {
        .method = VM_OBJECT_RPC_REVOKE,
        .arg0 = 1,
        .caller = &fake_caller,
    };
    failed += expect((NevaStatus)(int64_t)obj->base.vtable->rpc(
                         &obj->base, &revoke_bad)
                         == NEVA_STATUS_INVALID_ARGUMENT,
                     "revoke rejects nonzero arguments");
    NevaMessage revoke_msg = {
        .method = VM_OBJECT_RPC_REVOKE,
        .caller = &fake_caller,
    };
    failed += expect((NevaStatus)(int64_t)obj->base.vtable->rpc(
                         &obj->base, &revoke_msg)
                         == NEVA_STATUS_OK,
                     "VM_OBJECT_RPC_REVOKE succeeds");
    vm_object_get_info(obj, &info);
    failed += expect((info.flags & VM_OBJECT_FLAG_REVOKED) != 0
                         && info.generation == prev_gen + 1U,
                     "revoke sets VM_OBJECT_FLAG_REVOKED and bumps generation");
    failed += expect(vm_object_resize_anonymous(obj, 2 * USER_PAGE_SIZE)
                         == NEVA_STATUS_STALE,
                     "revoked VMO rejects resize with STALE");
    failed += expect((NevaStatus)(int64_t)obj->base.vtable->rpc(
                         &obj->base, &add_after_seal)
                         == NEVA_STATUS_STALE,
                     "revoked VMO rejects seal with STALE");

    obj->base.vtable->destroy(&obj->base);
    return failed;
}

static int test_pager_grow_multibatch_msync_and_death(void) {
    int failed = 0;
    NevaObject fake_port = { .type = NEVA_OBJECT_SERVICE_PORT, .ref_count = 1 };
    NevaObject fake_domain = { .type = NEVA_OBJECT_SERVICE_DOMAIN, .ref_count = 1 };
    PagerObject pager = {
        .base = { .type = NEVA_OBJECT_PAGER, .ref_count = 1 },
        .service_port = &fake_port,
        .service_domain = &fake_domain,
        .pager_id = 77ULL,
        .generation = 1ULL,
        .cache_limit_pages = 64ULL,
        .next_writeback_id = 1ULL,
        .service_port_generation = 1U,
    };
    spinlock_init(&pager.lock);

    NevaPagerVmObjectCreateV1 create = {
        .magic = NEVA_PAGER_VMO_CREATE_MAGIC,
        .version = NEVA_PAGER_ABI_VERSION,
        .size = sizeof(create),
        .flags = VM_OBJECT_FLAG_RESIZABLE,
        .max_prot = VM_PROT_READ | VM_PROT_WRITE,
        .stable_filesystem_id = 1,
        .stable_object_id = 2,
        .object_generation = 1,
        .size_bytes = 2U * USER_PAGE_SIZE,
        .expected_pager_generation = 1,
    };
    NevaStatus status = NEVA_STATUS_BAD_STATE;
    VmObject* obj = vm_object_create_pager(&pager, &create, &status);
    failed += expect(obj != NULL && status == NEVA_STATUS_OK,
                     "resizable writable pager VMO created");
    if (!obj) return failed;
    object_acquire(&obj->base);

    // 1. Pager-backed VMO grow capability + ownership gating (MF-2).
    NevaObject other_domain = { .type = NEVA_OBJECT_SERVICE_DOMAIN, .ref_count = 1 };
    NevaThread unpriv_client = {
        .id = 5U,
        .service_domain = (struct NevaServiceDomain*)&other_domain,
    };
    NevaThread pager_owner = {
        .id = 6U,
        .service_domain = (struct NevaServiceDomain*)&fake_domain,
    };
    failed += expect(handle_table_init(&unpriv_client) == 0
                     && handle_table_init(&pager_owner) == 0,
                     "handle tables initialized for pager VMO resize auth test");

    // Client holding WRITE|RPC (no ADMIN) must be rejected by capability layer.
    neva_handle_t client_wo_h = process_handle_register(
        &unpriv_client, &obj->base,
        HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC
            | HANDLE_RIGHT_INSPECT);
    // Client holding ADMIN from a different service domain must be rejected by RPC.
    neva_handle_t client_admin_h = process_handle_register(
        &unpriv_client, &obj->base,
        HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC
            | HANDLE_RIGHT_ADMIN);
    // Owning pager holding ADMIN control handle (even without WRITE) must pass.
    neva_handle_t owner_admin_h = process_handle_register(
        &pager_owner, &obj->base,
        HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT
            | HANDLE_RIGHT_ADMIN);

    failed += expect(
        process_handle_acquire_rpc(
            &unpriv_client, client_wo_h, VM_OBJECT_RPC_RESIZE, NULL) == NULL,
        "pager-backed VMO rejects WRITE-only handle without ADMIN on RESIZE");

    NevaObject* wrong_dom_obj = process_handle_acquire_rpc(
        &unpriv_client, client_admin_h, VM_OBJECT_RPC_RESIZE, NULL);
    failed += expect(wrong_dom_obj == &obj->base,
                     "ADMIN handle acquires pager VMO for ownership check");
    NevaMessage wrong_dom_msg = {
        .method = VM_OBJECT_RPC_RESIZE,
        .arg0 = 20U * USER_PAGE_SIZE,
        .caller = &unpriv_client,
    };
    failed += expect((NevaStatus)(int64_t)obj->base.vtable->rpc(
                         &obj->base, &wrong_dom_msg) == NEVA_STATUS_ACCESS_DENIED
                     && obj->size_bytes == 2U * USER_PAGE_SIZE
                     && obj->generation == 1ULL,
                     "non-owning service domain rejected on pager VMO grow");
    if (wrong_dom_obj) object_release(wrong_dom_obj);

    // Anonymous VMO still allows WRITE|RPC without ADMIN.
    VmObject* anon_vmo = vm_object_create_anonymous(
        USER_PAGE_SIZE, VM_PROT_READ | VM_PROT_WRITE, VM_OBJECT_FLAG_RESIZABLE);
    failed += expect(anon_vmo != NULL, "anonymous resizable VMO created");
    if (anon_vmo) {
        neva_handle_t anon_h = process_handle_register(
            &unpriv_client, &anon_vmo->base,
            HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC);
        NevaObject* anon_acq = process_handle_acquire_rpc(
            &unpriv_client, anon_h, VM_OBJECT_RPC_RESIZE, NULL);
        failed += expect(anon_acq == &anon_vmo->base,
                         "anonymous VMO still accepts WRITE|RPC RESIZE without ADMIN");
        if (anon_acq) object_release(anon_acq);
        process_handle_release(&unpriv_client, anon_h);
    }

    // Owning pager with ADMIN handle grows cleanly (2 -> 20 pages) and bumps generation!
    NevaObject* owner_acq = process_handle_acquire_rpc(
        &pager_owner, owner_admin_h, VM_OBJECT_RPC_RESIZE, NULL);
    failed += expect(owner_acq == &obj->base,
                     "owning pager ADMIN handle acquires VMO for RESIZE");
    NevaMessage grow_msg = {
        .method = VM_OBJECT_RPC_RESIZE,
        .arg0 = 20U * USER_PAGE_SIZE,
        .caller = &pager_owner,
    };
    failed += expect((NevaStatus)(int64_t)obj->base.vtable->rpc(
                         &obj->base, &grow_msg) == NEVA_STATUS_OK
                     && obj->size_bytes == 20U * USER_PAGE_SIZE
                     && obj->generation == 2ULL,
                     "owning pager grows VMO via VM_OBJECT_RPC_RESIZE and increments generation");
    if (owner_acq) object_release(owner_acq);

    // Shrink via RPC rejected (shrink must use PAGER_INVALIDATE_TRUNCATE).
    NevaMessage shrink_msg = grow_msg;
    shrink_msg.arg0 = 4U * USER_PAGE_SIZE;
    failed += expect((NevaStatus)(int64_t)obj->base.vtable->rpc(
                         &obj->base, &shrink_msg) == NEVA_STATUS_NOT_SUPPORTED
                     && obj->size_bytes == 20U * USER_PAGE_SIZE
                     && obj->generation == 2ULL,
                     "pager-backed VMO rejects shrink via VM_OBJECT_RPC_RESIZE");

    process_handle_release_all(&unpriv_client);
    process_handle_release_all(&pager_owner);

    // 2. Multi-batch SYS_MSYNC over 20 dirty pages (> NEVA_MSYNC_MAX_PAGES=8):
    //    must chain 3 batches (8 + 8 + 4) without ever exceeding 8 concurrent!
    for (uint64_t p = 0; p < 20U; p++) {
        VmObjectResidentPage* node = (VmObjectResidentPage*)kmalloc(
            sizeof(*node));
        node->physical_address = (uintptr_t)((0x80000ULL + p) * USER_PAGE_SIZE);
        node->object_generation = obj->generation;
        node->page_index = p;
        node->dirty_generation = p + 1U;
        vm_object_resident_insert_locked(obj, node);
        obj->resident_pages++;
        obj->dirty_pages++;
        pager.resident_pages++;
    }

    AddressSpace caller_as = { 0 };
    VmAreaBacking backing = { .object = obj, .references = 1U };
    VmArea area = {
        .start = USER_MMAP_BASE,
        .end = USER_MMAP_BASE + 20U * USER_PAGE_SIZE,
        .prot = VM_PROT_READ | VM_PROT_WRITE,
        .max_prot = VM_PROT_READ | VM_PROT_WRITE,
        .map_flags = VM_MAP_SHARED | VM_MAP_INHERIT,
        .kind = VM_AREA_VM_OBJECT,
        .object = obj,
        .accounting = &backing,
        .backing_offset = 0,
    };
    caller_as.vm.areas.head = &area;
    caller_as.vm.areas.tail = &area;
    caller_as.vm.areas.area_count = 1U;
    NevaThread msync_caller = { .id = 10U, .address_space = &caller_as };
    TrapFrame frame = { 0 };
    int blocked = 0;
    g_queued_call_count = 0U;
    g_max_concurrent_calls = 0U;
    g_total_writebacks_enqueued = 0U;
    g_last_event_completed = 0U;
    g_last_event_status = NEVA_STATUS_BAD_STATE;

    NevaStatus ms_st = vm_writeback_sync(
        &msync_caller, USER_MMAP_BASE, 20U * USER_PAGE_SIZE,
        0, NEVA_DEADLINE_INFINITE, &frame, &blocked);
    failed += expect(ms_st == NEVA_STATUS_OK && blocked == 1
                     && g_queued_call_count == NEVA_MSYNC_MAX_PAGES,
                     "20-page msync starts first 8-page batch");

    // Drive pager completions batch by batch (8 -> 8 -> 4 -> done!).
    uint32_t batches_seen = 0U;
    while (g_queued_call_count > 0U && batches_seen < 10U) {
        batches_seen++;
        uint32_t count = g_queued_call_count;
        TestQueuedPagerCall batch[32];
        memcpy(batch, g_queued_calls, count * sizeof(batch[0]));
        g_queued_call_count = 0U;
        for (uint32_t i = 0U; i < count; i++) {
            failed += expect(pager_writeback_complete(
                                 &pager, batch[i].fault.object_id,
                                 batch[i].fault.page_index,
                                 batch[i].fault.fault_cookie,
                                 batch[i].frame_id, NEVA_STATUS_OK, NULL)
                                 == NEVA_STATUS_OK,
                             "mark_clean completes batch page");
            if (batch[i].completion) {
                batch[i].completion(batch[i].context, NEVA_STATUS_OK, NULL);
            }
        }
    }
    failed += expect(batches_seen == 3U
                     && g_total_writebacks_enqueued == 20U
                     && g_max_concurrent_calls == NEVA_MSYNC_MAX_PAGES
                     && obj->dirty_pages == 0U
                     && g_last_event_status == NEVA_STATUS_OK,
                     "20-page msync completes across 3 batches (8+8+4) with 0 dirty remaining");

    // 2b. MF-1 regression: multi-page batch writeback where index 0 hits
    //     PEER_CLOSED and aborts all remaining pager->writebacks mid-loop!
    for (uint64_t p = 0; p < 4U; p++) {
        VmObjectResidentPage* res = vm_object_resident_find_locked(
            obj, obj->generation, p);
        if (res) {
            res->dirty_generation = 100U + p;
            obj->dirty_pages++;
        }
    }
    g_queued_call_count = 0U;
    g_last_event_completed = 0U;
    g_last_event_status = NEVA_STATUS_OK;
    g_abort_on_enqueue_pager = &pager;
    g_abort_on_enqueue_status = NEVA_STATUS_PEER_CLOSED;
    g_abort_on_enqueue_hits = 0U;
    blocked = 0;
    NevaStatus uaf_st = vm_writeback_sync(
        &msync_caller, USER_MMAP_BASE, 4U * USER_PAGE_SIZE,
        0, NEVA_DEADLINE_INFINITE, &frame, &blocked);
    failed += expect(uaf_st == NEVA_STATUS_IO && blocked == 0
                     && g_abort_on_enqueue_hits == 1U
                     && pager.writebacks == NULL
                     && g_last_event_status == NEVA_STATUS_IO,
                     "multi-page writeback handles mid-loop pager abort safely without UAF");
    // Reset dirty pages for subsequent tests.
    for (uint64_t p = 0; p < 4U; p++) {
        VmObjectResidentPage* res = vm_object_resident_find_locked(
            obj, obj->generation, p);
        if (res) {
            res->dirty_generation = 0;
            res->dirty_error = NEVA_STATUS_OK;
        }
    }
    obj->dirty_pages = 0U;

    // 3. Pager death after SERVICE_REPLY(OK) wakes ALL acknowledged fault waiters!
    // Grow VMO by 2 pages so pages 20 and 21 are non-resident (also verify
    // existing resident pages advance to generation 3!).
    uint64_t gen_before_grow2 = obj->generation;
    failed += expect(vm_object_resize_pager_grow(obj, &pager_owner,
                                                 22U * USER_PAGE_SIZE)
                         == NEVA_STATUS_OK
                     && obj->generation == gen_before_grow2 + 1ULL
                     && vm_object_resident_find_locked(obj, obj->generation, 0U)
                            != NULL,
                     "grow pager VMO advances generation and resident page generations");
    g_queued_call_count = 0U;
    g_woken_waiters = 0U;
    g_last_waiter_status = NEVA_STATUS_OK;

    PagerRequestSnapshot req_a = { 0 };
    PagerRequestSnapshot req_b = { 0 };
    PagerRequestWaiter* waiter_a = NULL;
    PagerRequestWaiter* waiter_b = NULL;
    AddressSpace fault_as = { 0 };
    NevaThread fault_t1 = { .id = 21U, .address_space = &fault_as };
    NevaThread fault_t2 = { .id = 22U, .address_space = &fault_as };
    failed += expect(pager_request_begin(&pager, obj, 20U, PAGER_ACCESS_READ,
                                         &req_a) == NEVA_STATUS_OK
                     && pager_request_waiter_enqueue_blocked(
                            &req_a, &fault_t1, &fault_as, USER_MMAP_BASE,
                            PAGER_ACCESS_READ, &waiter_a) == NEVA_STATUS_OK
                     && pager_request_publish(&req_a) == NEVA_STATUS_OK,
                     "first fault request published");
    failed += expect(pager_request_begin(&pager, obj, 21U, PAGER_ACCESS_READ,
                                         &req_b) == NEVA_STATUS_OK
                     && pager_request_waiter_enqueue_blocked(
                            &req_b, &fault_t2, &fault_as,
                            USER_MMAP_BASE + USER_PAGE_SIZE,
                            PAGER_ACCESS_READ, &waiter_b) == NEVA_STATUS_OK
                     && pager_request_publish(&req_b) == NEVA_STATUS_OK,
                     "second fault request published");
    failed += expect(g_queued_call_count == 2U, "two page-in calls queued");

    // Pager acknowledges req_a with SERVICE_REPLY(OK) (PAGER_DELIVERY_ACKNOWLEDGED),
    // then pager dies (req_b gets NEVA_STATUS_PEER_CLOSED from binding retirement!).
    g_queued_calls[0].completion(g_queued_calls[0].context, NEVA_STATUS_OK, NULL);
    failed += expect(req_a.request->delivery_state == PAGER_DELIVERY_ACKNOWLEDGED
                     && g_woken_waiters == 0U,
                     "req_a acknowledged without waking waiter");
    g_queued_calls[1].completion(
        g_queued_calls[1].context, NEVA_STATUS_PEER_CLOSED, NULL);
    failed += expect(g_woken_waiters == 2U
                     && g_last_waiter_status == NEVA_STATUS_PEER_CLOSED
                     && req_a.request->state == PAGER_REQUEST_STATE_TERMINAL
                     && req_b.request->state == PAGER_REQUEST_STATE_TERMINAL
                     && pager.in_flight_requests == 0U,
                     "pager death wakes BOTH queued AND already-acknowledged fault waiters");
    pager_request_snapshot_release(&req_a);
    pager_request_snapshot_release(&req_b);

    // Also test direct pager_object_retire_binding on a sole acknowledged request.
    g_queued_call_count = 0U;
    g_woken_waiters = 0U;
    PagerRequestSnapshot req_c = { 0 };
    PagerRequestWaiter* waiter_c = NULL;
    failed += expect(pager_request_begin(&pager, obj, 20U, PAGER_ACCESS_READ,
                                         &req_c) == NEVA_STATUS_OK
                     && pager_request_waiter_enqueue_blocked(
                            &req_c, &fault_t1, &fault_as, USER_MMAP_BASE,
                            PAGER_ACCESS_READ, &waiter_c) == NEVA_STATUS_OK
                     && pager_request_publish(&req_c) == NEVA_STATUS_OK,
                     "sole fault request published");
    g_queued_calls[0].completion(g_queued_calls[0].context, NEVA_STATUS_OK, NULL);
    pager_object_retire_binding(&pager, NULL);
    failed += expect(g_woken_waiters == 1U
                     && g_last_waiter_status == NEVA_STATUS_PEER_CLOSED
                     && pager.generation == 2ULL
                     && pager.in_flight_requests == 0U
                     && vm_object_resize_pager_grow(obj, &pager_owner,
                                                    24U * USER_PAGE_SIZE)
                            == NEVA_STATUS_STALE,
                     "retiring pager binding bumps generation and wakes acknowledged waiter");
    pager_request_snapshot_release(&req_c);

    object_release(&obj->base);
    return failed;
}

int main(void) {
    int failed = 0;
    failed += expect(vm_object_validate_anonymous(
        0, VM_PROT_READ, 0) == NEVA_STATUS_INVALID_ARGUMENT,
        "zero size rejected");
    failed += expect(vm_object_validate_anonymous(
        USER_PAGE_SIZE - 1, VM_PROT_READ, 0)
        == NEVA_STATUS_INVALID_ARGUMENT, "unaligned size rejected");
    failed += expect(vm_object_validate_anonymous(
        USER_PAGE_SIZE, VM_PROT_READ | VM_PROT_EXEC, 0)
        == NEVA_STATUS_ACCESS_DENIED, "anonymous execute rejected");
    failed += expect(vm_object_validate_anonymous(
        USER_PAGE_SIZE, VM_PROT_WRITE, 0)
        == NEVA_STATUS_INVALID_ARGUMENT, "write without read rejected");
    failed += expect(vm_object_validate_anonymous(
        USER_PAGE_SIZE, VM_PROT_READ, VM_OBJECT_FLAG_PAGER_BACKED)
        == NEVA_STATUS_INVALID_ARGUMENT, "pager flag rejected");

    VmObject* first = vm_object_create_anonymous(
        2 * USER_PAGE_SIZE, VM_PROT_READ | VM_PROT_WRITE,
        VM_OBJECT_FLAG_RESIZABLE);
    VmObject* second = vm_object_create_anonymous(
        USER_PAGE_SIZE, VM_PROT_READ, 0);
    failed += expect(first != NULL && second != NULL, "objects created");
    if (first && second) {
        NevaVmObjectInfoV1 info = { 0 };
        vm_object_get_info(first, &info);
        failed += expect(first->base.type == NEVA_OBJECT_VM_OBJECT,
                         "typed object");
        failed += expect(info.magic == NEVA_VM_OBJECT_INFO_MAGIC
                         && info.version == NEVA_PAGER_ABI_VERSION
                         && info.size == sizeof(info), "query header");
        failed += expect(info.flags
                         == (VM_OBJECT_FLAG_ANONYMOUS
                             | VM_OBJECT_FLAG_RESIZABLE), "query flags");
        failed += expect(info.max_prot == (VM_PROT_READ | VM_PROT_WRITE)
                         && info.size_bytes == 2 * USER_PAGE_SIZE,
                         "query bounds");
        failed += expect(info.object_id != 0
                         && second->object_id == info.object_id + 1,
                         "stable unique identity");
        failed += expect(info.generation == 1 && info.resident_pages == 0
                         && info.pager_id == 0, "initial state");
        failed += expect(vm_object_resize_anonymous(first, 3 * USER_PAGE_SIZE)
                             == NEVA_STATUS_OK, "anonymous grow");
        vm_object_get_info(first, &info);
        failed += expect(info.size_bytes == 3 * USER_PAGE_SIZE, "grown size");
        failed += expect(vm_object_resize_anonymous(second, 2 * USER_PAGE_SIZE)
                             == NEVA_STATUS_INVALID_ARGUMENT,
                         "non-resizable rejected");
    }
    if (first) first->base.vtable->destroy(&first->base);
    if (second) second->base.vtable->destroy(&second->base);
    failed += test_resident_scaling();
    failed += test_prefill_validation();
    failed += test_seal_and_revoke();
    failed += test_pager_grow_multibatch_msync_and_death();

    if (failed != 0) return 1;
    puts("vm_object_test: PASS");
    return 0;
}
