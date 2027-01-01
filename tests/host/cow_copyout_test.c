// Run the actual COW resolver, stack-growth, shared-dirty, and pager page-in
// copy_from_user / copy_to_user boundary paths with deterministic MMU/PMM stubs.
#include "../../core/vm_fault.c"
#include "user_access.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

static _Alignas(USER_PAGE_SIZE) uint8_t g_source[USER_PAGE_SIZE];
static _Alignas(USER_PAGE_SIZE) uint8_t g_private[USER_PAGE_SIZE];
static _Alignas(USER_PAGE_SIZE) uint8_t g_stack_page[USER_PAGE_SIZE];
static _Alignas(USER_PAGE_SIZE) uint8_t g_shared_page[USER_PAGE_SIZE];
static _Alignas(USER_PAGE_SIZE) uint8_t g_pager_page[USER_PAGE_SIZE];

static uintptr_t g_mapping;
static uintptr_t g_mapped_va;
static int g_writable, g_busy, g_fail_allocation, g_claims;
static uint32_t g_refs;

// Mode-specific state for stack / shared-dirty / pager page-in tests.
static uintptr_t g_stack_mapped_va;
static int g_stack_writable;
static uintptr_t g_vmo_va;
static uintptr_t g_vmo_phys;
static int g_vmo_writable;
static int g_dirty_enqueued;
static int g_pager_begun;
static int g_pager_published;
static int g_pager_released;
static int g_pager_fail_io;
static VmObjectResidentPage g_test_resident;
static PagerRequestRecord g_test_request;
static NevaThread g_current_thread;

void* kmalloc(size_t size) { return calloc(1, size); }
void kfree(void* ptr) { free(ptr); }
NevaObject* object_acquire(NevaObject* object) {
    if (object) object->ref_count++;
    return object;
}
void object_release(NevaObject* object) {
    if (object && object->ref_count > 0) object->ref_count--;
}
NevaThread* scheduler_current_thread(void) { return &g_current_thread; }
int arch_trap_frame_is_user(const TrapFrame* frame) {
    return frame != NULL && (frame->spsr_el1 & 0xFULL) == 0ULL;
}
uintptr_t arch_trap_frame_user_sp(const TrapFrame* frame) {
    return frame ? (uintptr_t)frame->sp_el0 : 0;
}
int fault_access_load_u8(const uint8_t* source, uint8_t* value) { *value = *source; return 0; }
int fault_access_store_u8(uint8_t* destination, uint8_t value) { *destination = value; return 0; }
int fault_access_copy(void* destination, const void* source, size_t size) {
    if (size == 0) return 0;
    if (!destination || !source) return -1;
    memcpy(destination, source, size);
    return 0;
}
uint32_t pmm_frame_refcount(uintptr_t page) {
    if (page == (uintptr_t)g_source) return g_refs;
    return 1U;
}
int pmm_cow_claim(uintptr_t page) {
    assert(page == (uintptr_t)g_source);
    g_claims++;
    if (g_busy) { g_busy--; return 1; }
    return 0;
}
void pmm_cow_claim_abort(uintptr_t page) { assert(page == (uintptr_t)g_source); }
void pmm_cow_claim_commit(uintptr_t page) { assert(page == (uintptr_t)g_source); g_refs--; }
uintptr_t pmm_alloc_committed_page(void) {
    if (g_fail_allocation) return 0;
    if (g_mapped_va == USER_MMAP_BASE) return (uintptr_t)g_private;
    return (uintptr_t)g_stack_page;
}
void pmm_free_page(uintptr_t page) { (void)page; }

int mmu_translate_user(AddressSpace* as, uintptr_t address, int write, uintptr_t* out) {
    (void)as;
    uintptr_t pg = page_floor(address);
    if (g_mapped_va != 0 && pg == g_mapped_va) {
        if (write && !g_writable) return -1;
        *out = g_mapping + (address - pg);
        return 0;
    }
    if (g_stack_mapped_va != 0 && pg == g_stack_mapped_va) {
        if (write && !g_stack_writable) return -1;
        *out = (uintptr_t)g_stack_page + (address - pg);
        return 0;
    }
    if (g_vmo_va != 0 && pg == g_vmo_va && g_vmo_phys != 0) {
        if (write && !g_vmo_writable) return -1;
        *out = g_vmo_phys + (address - pg);
        return 0;
    }
    return -1;
}
int mmu_user_executable(AddressSpace* as, uintptr_t address) {
    (void)as; (void)address; return 0;
}
int mmu_get_cow_page(AddressSpace* as, uintptr_t address, uintptr_t* source) {
    (void)as;
    if (g_mapped_va != 0 && address == g_mapped_va && !g_writable) {
        *source = g_mapping;
        return 0;
    }
    return -1;
}
int mmu_resolve_cow_page(AddressSpace* as, uintptr_t address, uintptr_t source, uintptr_t replacement) {
    (void)as;
    assert(address == g_mapped_va && source == g_mapping);
    if (replacement) g_mapping = replacement;
    g_writable = 1; return 0;
}
uintptr_t mmu_get_physical(AddressSpace* as, uintptr_t address) {
    (void)as;
    if (g_mapped_va != 0 && address == g_mapped_va) return g_mapping;
    if (g_stack_mapped_va != 0 && address == g_stack_mapped_va) {
        return (uintptr_t)g_stack_page;
    }
    if (g_vmo_va != 0 && address == g_vmo_va) return g_vmo_phys;
    return 0;
}
int mmu_map_page(AddressSpace* as, uintptr_t address, uintptr_t physical, uint64_t flags) {
    (void)as;
    if (physical == (uintptr_t)g_stack_page) {
        g_stack_mapped_va = address;
        g_stack_writable = (flags == PTE_USER_PRIVATE_RW);
        return 0;
    }
    return -1;
}
int mmu_remap_page(AddressSpace* as, uintptr_t address, uint64_t flags) {
    (void)as;
    if (g_vmo_va != 0 && address == g_vmo_va && g_vmo_phys != 0) {
        g_vmo_writable = (flags == PTE_USER_VM_OBJECT_RW);
        return 0;
    }
    return -1;
}
void mmu_prune_empty_user_tables(AddressSpace* as, uintptr_t start, uintptr_t end) {
    (void)as; (void)start; (void)end;
}
void mmu_sync_instruction_page(uintptr_t paddr) { (void)paddr; }

VmObjectResidentPage* vm_object_resident_find_locked(
        const VmObject* object, uint64_t generation, uint64_t page_index) {
    if (!object || g_test_resident.physical_address == 0) return NULL;
    if (generation != 0 && g_test_resident.object_generation != generation) {
        return NULL;
    }
    if (g_test_resident.page_index != page_index) return NULL;
    return &g_test_resident;
}

NevaStatus service_port_enqueue_pager_fault(
        NevaObject* port, uint32_t generation, const NevaPagerFaultV1* fault,
        NevaObject* grant, ServiceKernelCallCompletion completion, void* ctx) {
    (void)port; (void)generation; (void)grant;
    if (fault && fault->request == PAGER_REQUEST_DIRTY) {
        g_dirty_enqueued++;
        if (completion) completion(ctx, NEVA_STATUS_OK, NULL);
        return NEVA_STATUS_OK;
    }
    return NEVA_STATUS_NOT_SUPPORTED;
}

NevaStatus pager_dependency_admit(NevaThread* thread, uint64_t caller_pager_id,
                                  uint64_t target_pager_id) {
    (void)thread; (void)caller_pager_id; (void)target_pager_id;
    return NEVA_STATUS_OK;
}
void pager_dependency_release(NevaThread* thread) { (void)thread; }

NevaStatus pager_request_begin(PagerObject* pager, VmObject* object,
                               uint64_t page_index, PagerAccess access,
                               PagerRequestSnapshot* snapshot) {
    (void)access;
    g_pager_begun++;
    memset(&g_test_request, 0, sizeof(g_test_request));
    g_test_request.object = object;
    g_test_request.object_id = object->object_id;
    g_test_request.object_generation = object->generation;
    g_test_request.page_index = page_index;
    g_test_request.cookie = 42ULL;
    g_test_request.state = PAGER_REQUEST_STATE_ACTIVE;
    snapshot->pager = pager;
    snapshot->request = &g_test_request;
    snapshot->cookie = 42ULL;
    snapshot->created = 1U;
    return NEVA_STATUS_OK;
}

NevaStatus pager_request_publish(const PagerRequestSnapshot* snapshot) {
    (void)snapshot;
    g_pager_published++;
    if (g_pager_fail_io) {
        g_test_request.terminal_status = NEVA_STATUS_IO;
        g_test_request.state = PAGER_REQUEST_STATE_TERMINAL;
        return NEVA_STATUS_OK;
    }
    // Simulate pager SYS_PAGER_SUPPLY populating resident cache & mapping page.
    g_test_resident.physical_address = (uintptr_t)g_pager_page;
    g_test_resident.object_generation = g_test_request.object_generation;
    g_test_resident.page_index = g_test_request.page_index;
    g_vmo_phys = (uintptr_t)g_pager_page;
    g_vmo_writable = 0;
    g_test_request.terminal_status = NEVA_STATUS_OK;
    g_test_request.state = PAGER_REQUEST_STATE_TERMINAL;
    return NEVA_STATUS_OK;
}

void pager_request_snapshot_release(PagerRequestSnapshot* snapshot) {
    g_pager_released++;
    if (snapshot) *snapshot = (PagerRequestSnapshot){ 0 };
}

static void fake_backing_destroy(VmAreaBacking* backing) { (void)backing; }

static void setup(AddressSpace* as) {
    vm_area_pool_init();
    memset(as, 0, sizeof(*as));
    vm_address_state_init(&as->vm);
    as->vm.areas.quota = NULL;
    g_mapped_va = USER_MMAP_BASE;
    g_stack_mapped_va = 0;
    g_stack_writable = 0;
    g_vmo_va = 0;
    g_vmo_phys = 0;
    g_vmo_writable = 0;
    g_dirty_enqueued = 0;
    g_pager_begun = g_pager_published = g_pager_released = g_pager_fail_io = 0;
    memset(&g_test_resident, 0, sizeof(g_test_resident));
    memset(&g_current_thread, 0, sizeof(g_current_thread));
    g_current_thread.address_space = as;

    VmAreaSpec area = {
        .start = USER_MMAP_BASE, .end = USER_MMAP_BASE + USER_PAGE_SIZE,
        .prot = VM_PROT_READ | VM_PROT_WRITE, .max_prot = VM_PROT_READ | VM_PROT_WRITE,
        .map_flags = VM_MAP_PRIVATE | VM_MAP_ANONYMOUS | VM_MAP_INHERIT,
        .kind = VM_AREA_ANONYMOUS,
    };
    assert(vm_area_insert(&as->vm.areas, &area) == NEVA_STATUS_OK);
    memset(g_source, 0x5a, sizeof(g_source));
    memset(g_private, 0, sizeof(g_private));
    g_mapping = (uintptr_t)g_source;
    g_writable = g_fail_allocation = g_claims = 0;
    g_busy = 3; g_refs = 2;
}

static void test_copy_user_stack_growth(void) {
    AddressSpace as;
    vm_area_pool_init();
    memset(&as, 0, sizeof(as));
    vm_address_state_init(&as.vm);
    as.vm.areas.quota = NULL;
    g_mapped_va = 0;
    g_stack_mapped_va = 0;
    g_stack_writable = 0;
    g_vmo_va = 0;
    g_vmo_phys = 0;
    g_fail_allocation = 0;
    memset(g_stack_page, 0, sizeof(g_stack_page));

    VmAreaSpec guard = {
        .start = USER_STACK_GUARD_BASE,
        .end = USER_STACK_BASE,
        .prot = VM_PROT_NONE,
        .max_prot = VM_PROT_NONE,
        .map_flags = VM_MAP_PRIVATE | VM_MAP_INHERIT,
        .attributes = VM_AREA_RESERVED,
        .kind = VM_AREA_GUARD,
        .owner_id = VM_OWNER_STACK_GUARD,
    };
    VmAreaSpec stack = {
        .start = USER_STACK_BASE,
        .end = USER_STACK_TOP,
        .prot = VM_PROT_READ | VM_PROT_WRITE,
        .max_prot = VM_PROT_READ | VM_PROT_WRITE,
        .map_flags = VM_MAP_PRIVATE | VM_MAP_ANONYMOUS | VM_MAP_INHERIT,
        .attributes = VM_AREA_GROW_DOWN | VM_AREA_RESERVED,
        .kind = VM_AREA_STACK,
        .owner_id = VM_OWNER_STACK,
    };
    assert(vm_area_insert(&as.vm.areas, &guard) == NEVA_STATUS_OK);
    assert(vm_area_insert(&as.vm.areas, &stack) == NEVA_STATUS_OK);

    // Prepare a real 16 KiB kernel stack with the active EL0 TrapFrame at top.
    uint8_t* kstack = (uint8_t*)calloc(1, 16384U);
    assert(kstack != NULL);
    TrapFrame* user_frame = (TrapFrame*)(void*)(kstack + 16384U - sizeof(TrapFrame));
    memset(&g_current_thread, 0, sizeof(g_current_thread));
    g_current_thread.address_space = &as;
    g_current_thread.k_stack = kstack;

    uintptr_t target = USER_STACK_BASE - 2U * USER_PAGE_SIZE + 128U;
    const uint64_t payload = 0xCAFEBABE11223344ULL;

    // MF-3a: Wild pointer well below active user SP must NOT expand stack!
    user_frame->spsr_el1 = 0ULL; // EL0t
    user_frame->sp_el0 = USER_STACK_BASE + 2048U;
    assert(copy_to_user(&as, target, &payload, sizeof(payload)) == -1);
    assert(vm_area_find(&as.vm.areas, target) == NULL);
    // Stack guard page below live SP must also fail closed without growing.
    uintptr_t guard_va = USER_STACK_BASE - USER_PAGE_SIZE + 64U;
    assert(copy_from_user(&as, (void*)&user_frame->x[0], guard_va, 8U) == -1);
    assert(vm_area_find(&as.vm.areas, USER_STACK_BASE)->start == USER_STACK_BASE);

    // MF-3b: Thread running on sigaltstack / pthread stack in mmap must NOT
    // expand the main grow-down stack on a wild pointer below USER_STACK_BASE!
    user_frame->sp_el0 = USER_MMAP_BASE + USER_PAGE_SIZE;
    assert(copy_to_user(&as, target, &payload, sizeof(payload)) == -1);
    assert(vm_area_find(&as.vm.areas, target) == NULL);

    // MF-3c: Cross-AS copy or kernel TrapFrame must NOT expand target stack!
    user_frame->sp_el0 = target;
    user_frame->spsr_el1 = 0x5ULL; // EL1h kernel frame
    assert(copy_to_user(&as, target, &payload, sizeof(payload)) == -1);
    assert(vm_area_find(&as.vm.areas, target) == NULL);
    user_frame->spsr_el1 = 0ULL;
    AddressSpace other_as;
    memset(&other_as, 0, sizeof(other_as));
    g_current_thread.address_space = &other_as;
    assert(copy_to_user(&as, target, &payload, sizeof(payload)) == -1);
    assert(vm_area_find(&as.vm.areas, target) == NULL);
    g_current_thread.address_space = &as;

    // Legitimate stack buffer at active user SP (2 pages below initial
    // USER_STACK_BASE): must grow stack + fault in cleanly!
    user_frame->sp_el0 = target;
    assert(copy_to_user(&as, target, &payload, sizeof(payload)) == 0);
    const VmArea* grown = vm_area_find(&as.vm.areas, target);
    assert(grown != NULL && grown->kind == VM_AREA_STACK
           && grown->start == USER_STACK_BASE - 2U * USER_PAGE_SIZE);
    uint64_t readback = 0;
    assert(copy_from_user(&as, &readback, target, sizeof(readback)) == 0);
    assert(readback == payload);

    // Access past USER_STACK_MAX_BYTES ceiling must still fail closed.
    uintptr_t too_low = USER_STACK_TOP - USER_STACK_MAX_BYTES - USER_PAGE_SIZE;
    user_frame->sp_el0 = too_low;
    assert(copy_to_user(&as, too_low, &payload, sizeof(payload)) == -1);
    g_current_thread.k_stack = NULL;
    free(kstack);
    vm_area_map_destroy(&as.vm.areas);
}

static void test_copy_user_shared_dirty_and_pager_in(void) {
    AddressSpace as;
    vm_area_pool_init();
    memset(&as, 0, sizeof(as));
    vm_address_state_init(&as.vm);
    as.vm.areas.quota = NULL;
    g_mapped_va = 0;
    g_stack_mapped_va = 0;
    g_fail_allocation = 0;
    memset(&g_current_thread, 0, sizeof(g_current_thread));
    g_current_thread.address_space = &as;

    NevaObject fake_port = { .type = NEVA_OBJECT_SERVICE_PORT, .ref_count = 1 };
    NevaObject fake_domain = { .type = NEVA_OBJECT_SERVICE_DOMAIN, .ref_count = 1 };
    PagerObject pager = {
        .base = { .type = NEVA_OBJECT_PAGER, .ref_count = 2 },
        .service_port = &fake_port,
        .service_domain = &fake_domain,
        .pager_id = 9,
        .generation = 1,
        .cache_limit_pages = 16,
        .service_port_generation = 1,
    };
    spinlock_init(&pager.lock);

    VmObject object = {
        .base = { .type = NEVA_OBJECT_VM_OBJECT, .ref_count = 2 },
        .pager = &pager,
        .object_id = 100,
        .pager_id = 9,
        .pager_generation = 1,
        .generation = 1,
        .flags = VM_OBJECT_FLAG_PAGER_BACKED,
        .max_prot = VM_PROT_READ | VM_PROT_WRITE,
        .size_bytes = 2U * USER_PAGE_SIZE,
        .next_dirty_generation = 1,
    };
    spinlock_init(&object.lock);
    VmAreaBacking backing;
    vm_area_backing_init(&backing, &object, fake_backing_destroy);

    // 1) Clean shared writable pager page mapped RO -> copy_to_user marks dirty & promotes RW!
    uintptr_t shared_va = USER_MMAP_BASE + 4U * USER_PAGE_SIZE;
    VmAreaSpec shared_area = {
        .start = shared_va,
        .end = shared_va + USER_PAGE_SIZE,
        .prot = VM_PROT_READ | VM_PROT_WRITE,
        .max_prot = VM_PROT_READ | VM_PROT_WRITE,
        .map_flags = VM_MAP_SHARED | VM_MAP_INHERIT,
        .kind = VM_AREA_VM_OBJECT,
        .object = &object,
        .accounting = &backing,
        .backing_offset = 0,
    };
    assert(vm_area_insert(&as.vm.areas, &shared_area) == NEVA_STATUS_OK);
    memset(g_shared_page, 0x11, sizeof(g_shared_page));
    g_test_resident = (VmObjectResidentPage){
        .physical_address = (uintptr_t)g_shared_page,
        .object_generation = 1,
        .page_index = 0,
    };
    g_vmo_va = shared_va;
    g_vmo_phys = (uintptr_t)g_shared_page;
    g_vmo_writable = 0; // Initially mapped RO (clean)
    g_dirty_enqueued = 0;

    const uint64_t dirty_val = 0x5566778899AABBCCULL;
    assert(copy_to_user(&as, shared_va + 32, &dirty_val, sizeof(dirty_val)) == 0);
    assert(g_dirty_enqueued == 1 && g_vmo_writable == 1 && object.dirty_pages == 1);
    assert(memcmp(g_shared_page + 32, &dirty_val, sizeof(dirty_val)) == 0);

    // 2) Non-resident pager-backed page -> copy_from_user faults in via pager!
    uintptr_t pagein_va = USER_MMAP_BASE + 8U * USER_PAGE_SIZE;
    VmAreaSpec pagein_area = {
        .start = pagein_va,
        .end = pagein_va + USER_PAGE_SIZE,
        .prot = VM_PROT_READ,
        .max_prot = VM_PROT_READ | VM_PROT_WRITE,
        .map_flags = VM_MAP_PRIVATE | VM_MAP_INHERIT,
        .kind = VM_AREA_VM_OBJECT,
        .object = &object,
        .accounting = &backing,
        .backing_offset = USER_PAGE_SIZE,
    };
    assert(vm_area_insert(&as.vm.areas, &pagein_area) == NEVA_STATUS_OK);
    memset(&g_test_resident, 0, sizeof(g_test_resident));
    memset(g_pager_page, 0x7E, sizeof(g_pager_page));
    const char magic[] = "PAGER_COPY_FROM_USER_OK";
    memcpy(g_pager_page + 16, magic, sizeof(magic));
    g_vmo_va = pagein_va;
    g_vmo_phys = 0; // Non-resident!
    g_vmo_writable = 0;
    g_pager_begun = g_pager_published = g_pager_released = g_pager_fail_io = 0;

    char out_buf[sizeof(magic)] = { 0 };
    assert(copy_from_user(&as, out_buf, pagein_va + 16, sizeof(out_buf)) == 0);
    assert(g_pager_begun == 1 && g_pager_published == 1 && g_pager_released == 1);
    assert(memcmp(out_buf, magic, sizeof(magic)) == 0);

    // 3) Pager IO error during copy_from_user returns -1 cleanly.
    memset(&g_test_resident, 0, sizeof(g_test_resident));
    g_vmo_phys = 0;
    g_pager_fail_io = 1;
    assert(copy_from_user(&as, out_buf, pagein_va + 16, sizeof(out_buf)) == -1);
    assert(g_pager_begun == 2 && g_pager_published == 2 && g_pager_released == 2);

    vm_area_map_destroy(&as.vm.areas);
    vm_area_backing_reap_deferred();
}

int main(void) {
    AddressSpace as;
    setup(&as);
    const uint64_t value = 0x123456789abcdef0ULL;
    assert(copy_to_user(&as, USER_MMAP_BASE + 64, &value, sizeof(value)) == 0);
    assert(g_claims == 4 && g_writable && g_mapping == (uintptr_t)g_private);
    assert(memcmp(g_private + 64, &value, sizeof(value)) == 0);
    for (size_t i = 0; i < sizeof(g_source); i++) assert(g_source[i] == 0x5a);
    assert(copy_to_user(&as, USER_MMAP_BASE + USER_PAGE_SIZE - 4, &value, sizeof(value)) == -1);
    assert(g_private[USER_PAGE_SIZE - 1] == 0x5a);
    setup(&as);
    g_fail_allocation = 1;
    assert(copy_to_user(&as, USER_MMAP_BASE + 64, &value, sizeof(value)) == -1);
    assert(!g_writable && g_mapping == (uintptr_t)g_source && g_refs == 2);

    test_copy_user_stack_growth();
    test_copy_user_shared_dirty_and_pager_in();

    puts("COW copyout + stack growth + shared dirty + pager fault-in: PASS");
    return 0;
}
