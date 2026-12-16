#include "vm.h"

#include <stdio.h>

static int expect(int condition, const char* name) {
    if (condition) return 0;
    printf("FAIL: %s\n", name);
    return 1;
}

static void destroy_mapping_backing(VmAreaBacking* backing) {
    (void)backing;
}

static VmAreaSpec private_area(uintptr_t start, uint64_t pages,
                               VmProt max_prot, uint64_t owner) {
    return (VmAreaSpec){
        .start = start,
        .end = start + pages * USER_PAGE_SIZE,
        .prot = max_prot,
        .max_prot = max_prot,
        .map_flags = VM_MAP_PRIVATE | VM_MAP_ANONYMOUS | VM_MAP_INHERIT,
        .kind = VM_AREA_ANONYMOUS,
        .owner_id = owner,
    };
}

typedef struct {
    VmQuota used;
    VmQuota limit;
} ParentQuota;

static NevaStatus parent_charge(void* context, const VmQuota* delta) {
    ParentQuota* parent = (ParentQuota*)context;
    if (delta->reserved_pages
            > parent->limit.reserved_pages - parent->used.reserved_pages
        || delta->resident_pages
            > parent->limit.resident_pages - parent->used.resident_pages
        || delta->pinned_pages
            > parent->limit.pinned_pages - parent->used.pinned_pages) {
        return NEVA_STATUS_QUOTA_EXCEEDED;
    }
    parent->used.reserved_pages += delta->reserved_pages;
    parent->used.resident_pages += delta->resident_pages;
    parent->used.pinned_pages += delta->pinned_pages;
    return NEVA_STATUS_OK;
}

static void parent_release(void* context, const VmQuota* delta) {
    ParentQuota* parent = (ParentQuota*)context;
    parent->used.reserved_pages -= delta->reserved_pages;
    parent->used.resident_pages -= delta->resident_pages;
    parent->used.pinned_pages -= delta->pinned_pages;
}

int main(void) {
    int failed = 0;
    vm_area_pool_init();
    uint64_t managed_pages = VM_LIMIT_COMMITTED_PRIVATE_PAGES * 4ULL;
    uint64_t reserve_pages = managed_pages / 16U;
    if (reserve_pages < VM_SYSTEM_RESERVE_MIN_PAGES) {
        reserve_pages = VM_SYSTEM_RESERVE_MIN_PAGES;
    }
    uint64_t available_pages = reserve_pages
        + VM_LIMIT_COMMITTED_PRIVATE_PAGES + 3856ULL;
    failed += expect(vm_quota_system_init(managed_pages, available_pages)
                         == NEVA_STATUS_OK,
                     "global quota initialization");

    VmAddressState first;
    VmAddressState second;
    vm_address_state_init(&first);
    vm_address_state_init(&second);
    VmAreaSpec first_commit = private_area(
        USER_MMAP_BASE, VM_LIMIT_COMMITTED_PRIVATE_PAGES,
        VM_PROT_READ | VM_PROT_WRITE, 1);
    VmAreaSpec second_commit = private_area(
        USER_MMAP_BASE, 3856, VM_PROT_READ | VM_PROT_WRITE, 2);
    VmAreaSpec one_more = private_area(
        second_commit.end, 1, VM_PROT_READ | VM_PROT_WRITE, 3);
    failed += expect(vm_area_insert(&first.areas, &first_commit)
                         == NEVA_STATUS_OK,
                     "per-process commit boundary accepted");
    VmAreaSpec process_over = private_area(
        first_commit.end, 1, VM_PROT_READ | VM_PROT_WRITE, 4);
    failed += expect(vm_area_insert(&first.areas, &process_over)
                         == NEVA_STATUS_QUOTA_EXCEEDED,
                     "per-process commit boundary rejected");
    failed += expect(vm_area_insert(&second.areas, &second_commit)
                         == NEVA_STATUS_OK
                     && vm_area_insert(&second.areas, &one_more)
                         == NEVA_STATUS_QUOTA_EXCEEDED,
                     "global no-overcommit boundary rejected");
    vm_area_map_destroy(&first.areas);
    failed += expect(vm_area_insert(&second.areas, &one_more)
                         == NEVA_STATUS_OK,
                     "released global credit is reusable");
    vm_area_map_destroy(&second.areas);

    VmAddressState reserved_state;
    vm_address_state_init(&reserved_state);
    VmAreaSpec reserved = private_area(
        USER_MMAP_BASE, VM_LIMIT_RESERVED_PAGES, VM_PROT_READ, 5);
    VmAreaSpec reserved_over = private_area(
        reserved.end, 1, VM_PROT_READ, 6);
    failed += expect(vm_area_insert(&reserved_state.areas, &reserved)
                         == NEVA_STATUS_OK
                     && vm_area_insert(&reserved_state.areas, &reserved_over)
                         == NEVA_STATUS_QUOTA_EXCEEDED,
                     "reserved virtual-page boundary");
    vm_area_map_destroy(&reserved_state.areas);

    VmAddressState cow_state;
    vm_address_state_init(&cow_state);
    VmAreaSpec cow_area = private_area(
        USER_MMAP_BASE, 2, VM_PROT_READ | VM_PROT_WRITE, 9);
    failed += expect(vm_area_insert(&cow_state.areas, &cow_area)
                         == NEVA_STATUS_OK
                     && cow_state.quota.lazy_committed_pages == 2
                     && vm_quota_transfer_to_cow(
                         &cow_state, USER_MMAP_BASE) == NEVA_STATUS_OK
                     && cow_state.quota.lazy_committed_pages == 1,
                     "COW credit transfer");
    vm_quota_restore_from_cow(&cow_state, USER_MMAP_BASE);
    failed += expect(cow_state.quota.lazy_committed_pages == 2,
                     "COW credit rollback");
    vm_area_map_destroy(&cow_state.areas);

    VmAddressState shared_state;
    vm_address_state_init(&shared_state);
    VmAreaSpec shared = {
        .start = USER_SHM_BASE,
        .end = USER_SHM_BASE + 1024ULL * USER_PAGE_SIZE,
        .prot = VM_PROT_READ,
        .max_prot = VM_PROT_READ,
        .map_flags = VM_MAP_SHARED | VM_MAP_DONTFORK,
        .attributes = VM_AREA_RESERVED,
        .kind = VM_AREA_SHM,
        .object = &shared_state,
        .owner_id = 7,
    };
    failed += expect(vm_area_insert(&shared_state.areas, &shared)
                         == NEVA_STATUS_OK
                     && shared_state.quota.shared_mapped_pages == 1024ULL,
                     "shared mapping quota charge");

    for (uint64_t i = 0; i < VM_LIMIT_RESIDENT_PAGES; i++) {
        if (vm_quota_resident_acquire(&shared_state) != NEVA_STATUS_OK) {
            failed += expect(0, "resident boundary setup");
            break;
        }
    }
    failed += expect(vm_quota_resident_acquire(&shared_state)
                         == NEVA_STATUS_QUOTA_EXCEEDED,
                     "resident boundary rejected");
    failed += expect(vm_quota_pin_acquire(
                         &shared_state, VM_LIMIT_PINNED_PAGES)
                         == NEVA_STATUS_OK
                     && vm_quota_pin_acquire(&shared_state, 1)
                         == NEVA_STATUS_QUOTA_EXCEEDED,
                     "pinned boundary rejected");
    vm_quota_pin_release(&shared_state, VM_LIMIT_PINNED_PAGES);
    for (uint64_t i = 0; i < VM_LIMIT_RESIDENT_PAGES; i++) {
        vm_quota_resident_release(&shared_state);
    }
    vm_area_map_destroy(&shared_state.areas);

    VmAddressState object_shared_state;
    vm_address_state_init(&object_shared_state);
    VmAreaBacking object_backing;
    vm_area_backing_init(&object_backing, &object_shared_state,
                         destroy_mapping_backing);
    VmAreaSpec object_shared = {
        .start = USER_MMAP_BASE,
        .end = USER_MMAP_BASE
            + VM_LIMIT_SHARED_MAPPED_PAGES * USER_PAGE_SIZE,
        .prot = VM_PROT_READ,
        .max_prot = VM_PROT_READ,
        .map_flags = VM_MAP_SHARED | VM_MAP_DONTFORK,
        .kind = VM_AREA_VM_OBJECT,
        .object = &object_shared_state,
        .accounting = &object_backing,
        .owner_id = 12,
    };
    VmAreaSpec object_shared_over = object_shared;
    object_shared_over.start = object_shared.end;
    object_shared_over.end = object_shared.end + USER_PAGE_SIZE;
    failed += expect(vm_area_insert(&object_shared_state.areas,
                                    &object_shared) == NEVA_STATUS_OK
                     && object_shared_state.quota.shared_mapped_pages
                         == VM_LIMIT_SHARED_MAPPED_PAGES
                     && vm_area_insert(&object_shared_state.areas,
                                       &object_shared_over)
                         == NEVA_STATUS_QUOTA_EXCEEDED,
                     "shared VM-object mapping boundary");
    vm_area_map_destroy(&object_shared_state.areas);
    vm_area_backing_reap_deferred();
    failed += expect(object_shared_state.quota.shared_mapped_pages == 0,
                     "shared VM-object charge releases exactly");

    VmAddressState domain_state;
    vm_address_state_init(&domain_state);
    ParentQuota parent = {
        .limit = {
            .reserved_pages = 2,
            .resident_pages = 1,
            .pinned_pages = 1,
        },
    };
    vm_quota_set_parent(&domain_state, &parent, parent_charge, parent_release);
    VmAreaSpec domain_area = private_area(
        USER_MMAP_BASE, 2, VM_PROT_READ, 10);
    VmAreaSpec domain_over = private_area(
        domain_area.end, 1, VM_PROT_READ, 11);
    failed += expect(vm_area_insert(&domain_state.areas, &domain_area)
                         == NEVA_STATUS_OK
                     && vm_area_insert(&domain_state.areas, &domain_over)
                         == NEVA_STATUS_QUOTA_EXCEEDED
                     && parent.used.reserved_pages == 2,
                     "parent domain reserved-page ceiling is atomic");
    failed += expect(vm_quota_resident_acquire(&domain_state)
                         == NEVA_STATUS_OK
                     && vm_quota_resident_acquire(&domain_state)
                         == NEVA_STATUS_QUOTA_EXCEEDED
                     && vm_quota_pin_acquire(&domain_state, 1)
                         == NEVA_STATUS_OK
                     && vm_quota_pin_acquire(&domain_state, 1)
                         == NEVA_STATUS_QUOTA_EXCEEDED,
                     "parent domain resident and pin ceilings are enforced");
    vm_quota_resident_release(&domain_state);
    vm_quota_pin_release(&domain_state, 1);
    vm_area_map_destroy(&domain_state.areas);
    failed += expect(parent.used.reserved_pages == 0
                     && parent.used.resident_pages == 0
                     && parent.used.pinned_pages == 0,
                     "parent domain charges release exactly");

    VmAddressState uncommitted_state;
    vm_address_state_init(&uncommitted_state);
    VmAreaSpec uncommitted = {
        .start = USER_MMAP_BASE,
        .end = USER_MMAP_BASE + VM_LIMIT_RESERVED_PAGES * USER_PAGE_SIZE,
        .prot = VM_PROT_NONE,
        .max_prot = VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXEC,
        .map_flags = VM_MAP_PRIVATE | VM_MAP_ANONYMOUS | VM_MAP_INHERIT,
        .attributes = VM_AREA_UNCOMMITTED,
        .kind = VM_AREA_ANONYMOUS,
        .owner_id = 13,
    };
    failed += expect(vm_area_insert(&uncommitted_state.areas, &uncommitted)
                         == NEVA_STATUS_OK
                     && uncommitted_state.quota.reserved_pages
                         == VM_LIMIT_RESERVED_PAGES
                     && uncommitted_state.quota.committed_private_pages == 0,
                     "PROT_NONE reservation defers commit charge");
    uintptr_t slice_start = USER_MMAP_BASE + 32ULL * USER_PAGE_SIZE;
    uintptr_t slice_end = slice_start + 16ULL * USER_PAGE_SIZE;
    VmAreaProtection slice_prot = { 0 };
    failed += expect(vm_area_protect_prepare(
                         &uncommitted_state.areas, slice_start, slice_end,
                         VM_PROT_READ | VM_PROT_WRITE, &slice_prot)
                         == NEVA_STATUS_OK,
                     "prepare commit promotion on PROT_NONE slice");
    vm_area_protect_commit(&slice_prot);
    failed += expect(uncommitted_state.quota.committed_private_pages == 16ULL
                     && uncommitted_state.quota.lazy_committed_pages == 16ULL
                     && uncommitted_state.areas.area_count == 3,
                     "mprotect RW commits only the promoted slice");
    failed += expect(vm_area_protect_prepare(
                         &uncommitted_state.areas, slice_start, slice_end,
                         VM_PROT_NONE, &slice_prot)
                         == NEVA_STATUS_OK,
                     "prepare downgrade back to PROT_NONE");
    vm_area_protect_commit(&slice_prot);
    failed += expect(uncommitted_state.quota.committed_private_pages == 16ULL
                     && uncommitted_state.areas.area_count == 3,
                     "downgrade preserves commit charge without coalescing");
    vm_area_map_destroy(&uncommitted_state.areas);
    failed += expect(uncommitted_state.quota.reserved_pages == 0
                     && uncommitted_state.quota.committed_private_pages == 0,
                     "uncommitted reservation cleanup restores zero quota");

    failed += expect(vm_area_pool_available() == VM_GLOBAL_AREA_NODES,
                     "quota test VMA cleanup");
    if (failed == 0) puts("vm_quota_test: PASS");
    return failed == 0 ? 0 : 1;
}
