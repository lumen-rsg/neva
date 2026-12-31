#include "vm.h"

#ifndef NEVA_HOST_TEST
#include "audit_metrics.h"
#include "pmm.h"
#define RECORD_QUOTA_REJECT() \
    audit_metric_add(AUDIT_METRIC_QUOTA_REJECT, 1)
#define RECORD_COMMIT_ADD(pages) audit_metric_commit_add(pages)
#define RECORD_COMMIT_RELEASE(pages) audit_metric_commit_release(pages)
#define RECORD_RESIDENT_ADD(pages) audit_metric_resident_add(pages)
#define RECORD_RESIDENT_RELEASE(pages) audit_metric_resident_release(pages)
#else
#define RECORD_QUOTA_REJECT() ((void)0)
#define RECORD_COMMIT_ADD(pages) ((void)(pages))
#define RECORD_COMMIT_RELEASE(pages) ((void)(pages))
#define RECORD_RESIDENT_ADD(pages) ((void)(pages))
#define RECORD_RESIDENT_RELEASE(pages) ((void)(pages))
#endif

static int g_quota_ready;

#ifdef NEVA_HOST_TEST
static uint64_t g_host_commit_capacity;
static uint64_t g_host_lazy_commit;
#endif

static int add_overflows(uint64_t current, uint64_t delta, uint64_t limit) {
    return delta > UINT64_MAX - current || current + delta > limit;
}

static uint64_t area_pages(uintptr_t start, uintptr_t end) {
    return (uint64_t)((end - start) / USER_PAGE_SIZE);
}

static int area_counts_reserved(VmAreaKind kind) {
    return kind != VM_AREA_GUARD;
}

static int area_counts_commit(const VmAreaSpec* spec) {
    if ((spec->attributes & VM_AREA_UNCOMMITTED) != 0) return 0;
    if ((spec->map_flags & VM_MAP_PRIVATE) == 0
        || (spec->max_prot & VM_PROT_WRITE) == 0) {
        return 0;
    }
    return spec->kind == VM_AREA_ANONYMOUS || spec->kind == VM_AREA_IMAGE
        || spec->kind == VM_AREA_HEAP || spec->kind == VM_AREA_STACK
        || spec->kind == VM_AREA_PAGER || spec->kind == VM_AREA_VM_OBJECT;
}

static int area_counts_shared(const VmAreaSpec* spec) {
    return spec->kind == VM_AREA_SHM
        || (spec->kind == VM_AREA_VM_OBJECT
            && (spec->map_flags & VM_MAP_SHARED) != 0);
}

static int area_counts_pinned(const VmAreaSpec* spec) {
    return spec->kind == VM_AREA_PAGER
        && (spec->attributes & VM_AREA_LOCKED) != 0;
}

static NevaStatus parent_charge(VmQuota* quota, const VmQuota* delta) {
    if (!quota->parent_charge) return NEVA_STATUS_OK;
    return quota->parent_charge(quota->parent_context, delta);
}

static void parent_release(VmQuota* quota, const VmQuota* delta) {
    if (quota->parent_release) {
        quota->parent_release(quota->parent_context, delta);
    }
}

static NevaStatus reserve_global_commit(uint64_t pages) {
    if (pages == 0 || !g_quota_ready) return NEVA_STATUS_OK;
#ifdef NEVA_HOST_TEST
    if (pages > g_host_commit_capacity - g_host_lazy_commit) {
        RECORD_QUOTA_REJECT();
        return NEVA_STATUS_QUOTA_EXCEEDED;
    }
    g_host_lazy_commit += pages;
    return NEVA_STATUS_OK;
#else
    if (pages > SIZE_MAX || pmm_commit_reserve((size_t)pages) < 0) {
        RECORD_QUOTA_REJECT();
        return NEVA_STATUS_QUOTA_EXCEEDED;
    }
    return NEVA_STATUS_OK;
#endif
}

static void release_global_commit(uint64_t pages) {
    if (pages == 0 || !g_quota_ready) return;
#ifdef NEVA_HOST_TEST
    if (pages <= g_host_lazy_commit) g_host_lazy_commit -= pages;
#else
    if (pages <= SIZE_MAX) pmm_commit_release((size_t)pages);
#endif
}

static void materialize_global_commit(uint64_t pages) {
    if (pages == 0 || !g_quota_ready) return;
#ifdef NEVA_HOST_TEST
    if (pages <= g_host_lazy_commit) g_host_lazy_commit -= pages;
#else
    if (pages <= SIZE_MAX) pmm_commit_materialize((size_t)pages);
#endif
}

static void restore_global_commit(uint64_t pages) {
    if (pages == 0 || !g_quota_ready) return;
#ifdef NEVA_HOST_TEST
    if (pages <= g_host_commit_capacity - g_host_lazy_commit) {
        g_host_lazy_commit += pages;
    }
#else
    if (pages <= SIZE_MAX) pmm_commit_restore((size_t)pages);
#endif
}

NevaStatus vm_quota_system_init(uint64_t managed_pages,
                                uint64_t available_pages) {
    uint64_t reserve = managed_pages / 16U;
    if (reserve < VM_SYSTEM_RESERVE_MIN_PAGES) {
        reserve = VM_SYSTEM_RESERVE_MIN_PAGES;
    }
    if (g_quota_ready || reserve == 0 || reserve >= available_pages) {
        return NEVA_STATUS_NO_MEMORY;
    }
#ifdef NEVA_HOST_TEST
    g_host_commit_capacity = available_pages - reserve;
    g_host_lazy_commit = 0;
#else
    if (reserve > SIZE_MAX || pmm_commit_pool_init((size_t)reserve) < 0) {
        return NEVA_STATUS_NO_MEMORY;
    }
#endif
    g_quota_ready = 1;
    return NEVA_STATUS_OK;
}

int vm_area_counts_commit(const VmArea* area) {
    if (!area) return 0;
    VmAreaSpec spec = {
        .start = area->start,
        .end = area->end,
        .max_prot = area->max_prot,
        .map_flags = area->map_flags,
        .attributes = area->attributes,
        .kind = area->kind,
    };
    return area_counts_commit(&spec);
}

void vm_quota_area_delta(const VmAreaSpec* spec, VmQuota* accum) {
    if (!spec || !accum || spec->start >= spec->end) return;
    uint64_t pages = area_pages(spec->start, spec->end);
    if (area_counts_reserved(spec->kind)) accum->reserved_pages += pages;
    if (area_counts_commit(spec)) accum->committed_private_pages += pages;
    if (area_counts_shared(spec)) accum->shared_mapped_pages += pages;
    if (area_counts_pinned(spec)) accum->pinned_pages += pages;
}

NevaStatus vm_quota_area_charge_batch(VmQuota* quota, const VmQuota* delta) {
    if (!quota || !delta) return NEVA_STATUS_INVALID_ARGUMENT;
    uint64_t reserved = delta->reserved_pages;
    uint64_t committed = delta->committed_private_pages;
    uint64_t shared = delta->shared_mapped_pages;
    uint64_t pinned = delta->pinned_pages;
    if (add_overflows(quota->reserved_pages, reserved,
                      VM_LIMIT_RESERVED_PAGES)
        || add_overflows(quota->committed_private_pages, committed,
                         VM_LIMIT_COMMITTED_PRIVATE_PAGES)
        || add_overflows(quota->shared_mapped_pages, shared,
                         VM_LIMIT_SHARED_MAPPED_PAGES)
        || add_overflows(quota->pinned_pages, pinned,
                         VM_LIMIT_PINNED_PAGES)) {
        RECORD_QUOTA_REJECT();
        return NEVA_STATUS_QUOTA_EXCEEDED;
    }
    VmQuota parent_delta = {
        .reserved_pages = reserved,
        .committed_private_pages = committed,
        .shared_mapped_pages = shared,
        .pinned_pages = pinned,
    };
    NevaStatus status = parent_charge(quota, &parent_delta);
    if (status != NEVA_STATUS_OK) {
        if (status == NEVA_STATUS_QUOTA_EXCEEDED) RECORD_QUOTA_REJECT();
        return status;
    }
    status = reserve_global_commit(committed);
    if (status != NEVA_STATUS_OK) {
        parent_release(quota, &parent_delta);
        return status;
    }

    quota->reserved_pages += reserved;
    quota->committed_private_pages += committed;
    quota->lazy_committed_pages += committed;
    quota->shared_mapped_pages += shared;
    quota->pinned_pages += pinned;
    RECORD_COMMIT_ADD(committed);
    return NEVA_STATUS_OK;
}

NevaStatus vm_quota_area_charge(VmQuota* quota, const VmAreaSpec* spec) {
    if (!quota || !spec || spec->start >= spec->end) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    VmQuota delta = { 0 };
    vm_quota_area_delta(spec, &delta);
    return vm_quota_area_charge_batch(quota, &delta);
}

void vm_quota_area_release(VmQuota* quota, const VmArea* area,
                           uintptr_t start, uintptr_t end) {
    if (!quota || !area || start >= end || start < area->start
        || end > area->end) {
        return;
    }
    VmAreaSpec spec = {
        .start = start,
        .end = end,
        .max_prot = area->max_prot,
        .map_flags = area->map_flags,
        .attributes = area->attributes,
        .kind = area->kind,
    };
    uint64_t pages = area_pages(start, end);
    uint64_t reserved = area_counts_reserved(area->kind) ? pages : 0;
    uint64_t committed = area_counts_commit(&spec) ? pages : 0;
    uint64_t shared = area_counts_shared(&spec) ? pages : 0;
    uint64_t pinned = area_counts_pinned(&spec) ? pages : 0;
    if (reserved > quota->reserved_pages
        || committed > quota->committed_private_pages
        || committed > quota->lazy_committed_pages
        || shared > quota->shared_mapped_pages
        || pinned > quota->pinned_pages) {
        return;
    }
    quota->reserved_pages -= reserved;
    quota->committed_private_pages -= committed;
    quota->lazy_committed_pages -= committed;
    quota->shared_mapped_pages -= shared;
    quota->pinned_pages -= pinned;
    RECORD_COMMIT_RELEASE(committed);
    VmQuota delta = {
        .reserved_pages = reserved,
        .committed_private_pages = committed,
        .shared_mapped_pages = shared,
        .pinned_pages = pinned,
    };
    parent_release(quota, &delta);
    release_global_commit(committed);
}

NevaStatus vm_quota_commit_acquire(VmQuota* quota, uint64_t pages) {
    if (!quota) return NEVA_STATUS_INVALID_ARGUMENT;
    if (pages == 0) return NEVA_STATUS_OK;
    if (add_overflows(quota->committed_private_pages, pages,
                      VM_LIMIT_COMMITTED_PRIVATE_PAGES)) {
        RECORD_QUOTA_REJECT();
        return NEVA_STATUS_QUOTA_EXCEEDED;
    }
    VmQuota delta = { .committed_private_pages = pages };
    NevaStatus status = parent_charge(quota, &delta);
    if (status != NEVA_STATUS_OK) {
        if (status == NEVA_STATUS_QUOTA_EXCEEDED) RECORD_QUOTA_REJECT();
        return status;
    }
    status = reserve_global_commit(pages);
    if (status != NEVA_STATUS_OK) {
        parent_release(quota, &delta);
        return status;
    }
    quota->committed_private_pages += pages;
    quota->lazy_committed_pages += pages;
    RECORD_COMMIT_ADD(pages);
    return NEVA_STATUS_OK;
}

void vm_quota_commit_release(VmQuota* quota, uint64_t pages) {
    if (!quota || pages == 0
        || pages > quota->committed_private_pages
        || pages > quota->lazy_committed_pages) {
        return;
    }
    quota->committed_private_pages -= pages;
    quota->lazy_committed_pages -= pages;
    RECORD_COMMIT_RELEASE(pages);
    VmQuota delta = { .committed_private_pages = pages };
    parent_release(quota, &delta);
    release_global_commit(pages);
}

void vm_quota_snapshot(const VmAddressState* state, VmQuota* snapshot) {
    if (!snapshot) return;
    if (!state) {
        *snapshot = (VmQuota){ 0 };
        return;
    }
    *snapshot = (VmQuota){
        .reserved_pages = state->quota.reserved_pages,
        .committed_private_pages = state->quota.committed_private_pages,
        .resident_pages = state->quota.resident_pages,
        .shared_mapped_pages = state->quota.shared_mapped_pages,
        .pinned_pages = state->quota.pinned_pages,
        .lazy_committed_pages = state->quota.lazy_committed_pages,
    };
}

void vm_quota_set_parent(VmAddressState* state, void* context,
                         VmQuotaParentCharge charge,
                         VmQuotaParentRelease release) {
    if (!state) return;
    state->quota.parent_context = context;
    state->quota.parent_charge = charge;
    state->quota.parent_release = release;
}

NevaStatus vm_quota_resident_acquire_batch(VmAddressState* state,
                                           uint64_t pages) {
    if (!state) return NEVA_STATUS_INVALID_ARGUMENT;
    if (pages == 0) return NEVA_STATUS_OK;
    if (add_overflows(state->quota.resident_pages, pages,
                      VM_LIMIT_RESIDENT_PAGES)) {
        RECORD_QUOTA_REJECT();
        return NEVA_STATUS_QUOTA_EXCEEDED;
    }
    VmQuota delta = { .resident_pages = pages };
    NevaStatus status = parent_charge(&state->quota, &delta);
    if (status != NEVA_STATUS_OK) {
        if (status == NEVA_STATUS_QUOTA_EXCEEDED) RECORD_QUOTA_REJECT();
        return status;
    }
    state->quota.resident_pages += pages;
    RECORD_RESIDENT_ADD(pages);
    return NEVA_STATUS_OK;
}

NevaStatus vm_quota_resident_acquire(VmAddressState* state) {
    return vm_quota_resident_acquire_batch(state, 1U);
}

void vm_quota_resident_release_batch(VmAddressState* state, uint64_t pages) {
    if (!state || pages == 0) return;
    if (pages > state->quota.resident_pages) {
        pages = state->quota.resident_pages;
    }
    if (pages == 0) return;
    state->quota.resident_pages -= pages;
    RECORD_RESIDENT_RELEASE(pages);
    VmQuota delta = { .resident_pages = pages };
    parent_release(&state->quota, &delta);
}

void vm_quota_resident_release(VmAddressState* state) {
    vm_quota_resident_release_batch(state, 1U);
}

NevaStatus vm_quota_pin_acquire(VmAddressState* state, uint64_t pages) {
    if (!state || add_overflows(state->quota.pinned_pages, pages,
                                VM_LIMIT_PINNED_PAGES)) {
        if (state) RECORD_QUOTA_REJECT();
        return state ? NEVA_STATUS_QUOTA_EXCEEDED
                     : NEVA_STATUS_INVALID_ARGUMENT;
    }
    VmQuota delta = { .pinned_pages = pages };
    NevaStatus status = parent_charge(&state->quota, &delta);
    if (status != NEVA_STATUS_OK) {
        if (status == NEVA_STATUS_QUOTA_EXCEEDED) RECORD_QUOTA_REJECT();
        return status;
    }
    state->quota.pinned_pages += pages;
    return NEVA_STATUS_OK;
}

void vm_quota_pin_release(VmAddressState* state, uint64_t pages) {
    if (state && pages <= state->quota.pinned_pages) {
        state->quota.pinned_pages -= pages;
        VmQuota delta = { .pinned_pages = pages };
        parent_release(&state->quota, &delta);
    }
}

void vm_quota_materialize_area(VmAddressState* state, const VmArea* area) {
    if (!state || !area) return;
    if (vm_area_counts_commit(area) && state->quota.lazy_committed_pages > 0) {
        state->quota.lazy_committed_pages--;
        materialize_global_commit(1);
    }
}

void vm_quota_materialize(VmAddressState* state, uintptr_t virtual_address) {
    if (!state) return;
    const VmArea* area = vm_area_find(&state->areas, virtual_address);
    vm_quota_materialize_area(state, area);
}

void vm_quota_dematerialize_batch(VmAddressState* state, uint64_t pages) {
    if (!state || pages == 0) return;
    uint64_t avail = state->quota.committed_private_pages
        - state->quota.lazy_committed_pages;
    if (pages > avail) pages = avail;
    if (pages == 0) return;
    state->quota.lazy_committed_pages += pages;
    restore_global_commit(pages);
}

void vm_quota_dematerialize_area(VmAddressState* state, const VmArea* area) {
    if (!state || !area) return;
    if (vm_area_counts_commit(area)) {
        vm_quota_dematerialize_batch(state, 1U);
    }
}

void vm_quota_dematerialize(VmAddressState* state,
                            uintptr_t virtual_address) {
    if (!state) return;
    const VmArea* area = vm_area_find(&state->areas, virtual_address);
    vm_quota_dematerialize_area(state, area);
}

NevaStatus vm_quota_transfer_to_cow_batch(VmAddressState* state,
                                          uint64_t pages) {
    if (!state) return NEVA_STATUS_INVALID_ARGUMENT;
    if (pages == 0) return NEVA_STATUS_OK;
    if (state->quota.lazy_committed_pages < pages) {
        return NEVA_STATUS_FAULT;
    }
    state->quota.lazy_committed_pages -= pages;
    return NEVA_STATUS_OK;
}

NevaStatus vm_quota_transfer_to_cow_area(VmAddressState* state,
                                         const VmArea* area) {
    if (!state) return NEVA_STATUS_INVALID_ARGUMENT;
    if (!area) return NEVA_STATUS_NOT_FOUND;
    if (!vm_area_counts_commit(area)) return NEVA_STATUS_OK;
    return vm_quota_transfer_to_cow_batch(state, 1U);
}

NevaStatus vm_quota_transfer_to_cow(VmAddressState* state,
                                    uintptr_t virtual_address) {
    if (!state) return NEVA_STATUS_INVALID_ARGUMENT;
    const VmArea* area = vm_area_find(&state->areas, virtual_address);
    return vm_quota_transfer_to_cow_area(state, area);
}

void vm_quota_restore_from_cow_batch(VmAddressState* state, uint64_t pages) {
    if (!state || pages == 0) return;
    uint64_t avail = state->quota.committed_private_pages
        - state->quota.lazy_committed_pages;
    if (pages > avail) pages = avail;
    state->quota.lazy_committed_pages += pages;
}

void vm_quota_restore_from_cow_area(VmAddressState* state, const VmArea* area) {
    if (!state || !area) return;
    if (vm_area_counts_commit(area)) {
        vm_quota_restore_from_cow_batch(state, 1U);
    }
}

void vm_quota_restore_from_cow(VmAddressState* state,
                               uintptr_t virtual_address) {
    if (!state) return;
    const VmArea* area = vm_area_find(&state->areas, virtual_address);
    vm_quota_restore_from_cow_area(state, area);
}
