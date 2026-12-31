#include "vm_internal.h"

static inline size_t retained_hash(uintptr_t virtual_address, uint32_t mask) {
    uintptr_t page = virtual_address >> 12;
    page ^= page >> 11;
    return (size_t)(page & mask);
}

static void retained_ensure_table(VmAddressState* state) {
    if (state->retained_buckets) return;
    for (size_t i = 0; i < VM_RETAINED_INLINE_BUCKETS; i++) {
        state->retained_inline_buckets[i] = NULL;
    }
    state->retained_buckets = state->retained_inline_buckets;
    state->retained_bucket_mask = VM_RETAINED_INLINE_BUCKETS - 1U;
}

static void retained_maybe_grow(VmAddressState* state) {
    if (state->retained_count < 32U
        || state->retained_buckets != state->retained_inline_buckets) {
        return;
    }
    VmRetainedPage** table = vm_retained_table_acquire();
    if (!table) return;
    uint32_t new_mask = VM_RETAINED_DYNAMIC_BUCKETS - 1U;
    for (VmRetainedPage* page = state->retained_pages; page;
         page = page->next) {
        size_t bucket = retained_hash(page->virtual_address, new_mask);
        page->hash_next = table[bucket];
        table[bucket] = page;
    }
    for (size_t i = 0; i < VM_RETAINED_INLINE_BUCKETS; i++) {
        state->retained_inline_buckets[i] = NULL;
    }
    state->retained_buckets = table;
    state->retained_bucket_mask = new_mask;
}

static VmRetainedPage* retained_find_node(const VmAddressState* state,
                                          uintptr_t virtual_address) {
    if (!state || !state->retained_pages) return NULL;
    VmRetainedPage* const* buckets = state->retained_buckets
        ? state->retained_buckets : state->retained_inline_buckets;
    uint32_t mask = state->retained_buckets
        ? state->retained_bucket_mask : (VM_RETAINED_INLINE_BUCKETS - 1U);
    size_t bucket = retained_hash(virtual_address, mask);
    for (VmRetainedPage* page = buckets[bucket]; page; page = page->hash_next) {
        if (page->virtual_address == virtual_address) return page;
    }
    return NULL;
}

static void retained_link(VmAddressState* state, VmRetainedPage* node) {
    retained_ensure_table(state);
    node->prev = NULL;
    node->next = state->retained_pages;
    if (state->retained_pages) state->retained_pages->prev = node;
    state->retained_pages = node;

    size_t bucket = retained_hash(node->virtual_address,
                                  state->retained_bucket_mask);
    node->hash_next = state->retained_buckets[bucket];
    state->retained_buckets[bucket] = node;

    state->retained_count++;
    if (node->state == VM_PAGE_FAULTING) {
        state->faulting_count++;
    } else if (node->state == VM_PAGE_RETAINED) {
        if (node->virtual_address < state->retained_min_va) {
            state->retained_min_va = node->virtual_address;
        }
        uintptr_t page_end = node->virtual_address + USER_PAGE_SIZE;
        if (page_end > state->retained_max_va) {
            state->retained_max_va = page_end;
        }
    }
    retained_maybe_grow(state);
}

static void retained_unlink(VmAddressState* state, VmRetainedPage* node) {
    if (node->prev) node->prev->next = node->next;
    else state->retained_pages = node->next;
    if (node->next) node->next->prev = node->prev;

    size_t bucket = retained_hash(node->virtual_address,
                                  state->retained_bucket_mask);
    VmRetainedPage** hash_link = &state->retained_buckets[bucket];
    while (*hash_link) {
        if (*hash_link == node) {
            *hash_link = node->hash_next;
            break;
        }
        hash_link = &(*hash_link)->hash_next;
    }

    if (node->state == VM_PAGE_FAULTING && state->faulting_count > 0) {
        state->faulting_count--;
    }
    if (state->retained_count > 0) state->retained_count--;
    if (state->retained_count <= state->faulting_count) {
        state->retained_min_va = UINTPTR_MAX;
        state->retained_max_va = 0U;
    }

    node->prev = NULL;
    node->next = NULL;
    node->hash_next = NULL;

    if (state->retained_count == 0 && state->retained_buckets != NULL
        && state->retained_buckets != state->retained_inline_buckets) {
        vm_retained_table_release(state->retained_buckets);
        state->retained_buckets = state->retained_inline_buckets;
        state->retained_bucket_mask = VM_RETAINED_INLINE_BUCKETS - 1U;
    }
}

NevaStatus vm_retained_reserve(size_t count,
                               VmRetainedReservation* reservation) {
    if (!reservation || reservation->nodes || reservation->count != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (count == 0) return NEVA_STATUS_OK;
    VmRetainedPage* nodes = NULL;
    if (!vm_retained_nodes_acquire_batch(count, &nodes)) {
        return NEVA_STATUS_NO_MEMORY;
    }
    reservation->nodes = nodes;
    reservation->count = count;
    return NEVA_STATUS_OK;
}

void vm_retained_cancel(VmRetainedReservation* reservation) {
    if (!reservation) return;
    vm_retained_nodes_release_list(reservation->nodes);
    reservation->nodes = NULL;
    reservation->count = 0;
}

NevaStatus vm_retained_publish(VmAddressState* state,
                               VmRetainedReservation* reservation,
                               uintptr_t virtual_address,
                               uintptr_t physical_address) {
    if (!state || !reservation || !reservation->nodes
        || physical_address == 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (retained_find_node(state, virtual_address) != NULL) {
        return NEVA_STATUS_ALREADY_EXISTS;
    }
    VmRetainedPage* node = reservation->nodes;
    reservation->nodes = node->next;
    reservation->count--;
    node->virtual_address = virtual_address;
    node->physical_address = physical_address;
    node->state = VM_PAGE_RETAINED;
    retained_link(state, node);
    return NEVA_STATUS_OK;
}

uintptr_t vm_retained_find(const VmAddressState* state,
                           uintptr_t virtual_address) {
    const VmRetainedPage* page = retained_find_node(state, virtual_address);
    if (!page || page->state != VM_PAGE_RETAINED) return 0;
    return page->physical_address;
}

int vm_retained_has_in_range(const VmAddressState* state,
                             uintptr_t start, uintptr_t end) {
    if (!state || state->retained_count <= state->faulting_count
        || start >= end) {
        return 0;
    }
    if (end <= state->retained_min_va || start >= state->retained_max_va) {
        return 0;
    }
    if (state->retained_count > 16U
        && (end - start) <= 16U * USER_PAGE_SIZE) {
        uintptr_t va = start & ~(uintptr_t)(USER_PAGE_SIZE - 1U);
        while (va < end) {
            if (va >= start) {
                const VmRetainedPage* page = retained_find_node(state, va);
                if (page && page->state == VM_PAGE_RETAINED) return 1;
            }
            if (end - va <= USER_PAGE_SIZE) break;
            va += USER_PAGE_SIZE;
        }
        return 0;
    }
    for (const VmRetainedPage* page = state->retained_pages; page;
         page = page->next) {
        if (page->state == VM_PAGE_RETAINED
            && page->virtual_address >= start
            && page->virtual_address < end) {
            return 1;
        }
    }
    return 0;
}

uintptr_t vm_retained_take(VmAddressState* state, uintptr_t virtual_address) {
    if (!state) return 0;
    VmRetainedPage* page = retained_find_node(state, virtual_address);
    if (!page || page->state != VM_PAGE_RETAINED) return 0;
    uintptr_t physical = page->physical_address;
    retained_unlink(state, page);
    vm_retained_node_release(page);
    return physical;
}

NevaStatus vm_fault_page_claim(VmAddressState* state,
                               uintptr_t virtual_address,
                               uint64_t* claim_id) {
    if (!state || !claim_id
        || (virtual_address & (USER_PAGE_SIZE - 1)) != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (retained_find_node(state, virtual_address) != NULL) {
        return NEVA_STATUS_BUSY;
    }
    VmRetainedPage* page = vm_fault_claim_node_acquire();
    if (!page) return NEVA_STATUS_NO_MEMORY;
    page->virtual_address = virtual_address;
    page->physical_address = 0;
    page->claim_id++;
    if (page->claim_id == 0) page->claim_id++;
    page->state = VM_PAGE_FAULTING;
    retained_link(state, page);
    *claim_id = page->claim_id;
    return NEVA_STATUS_OK;
}

int vm_fault_page_release(VmAddressState* state, uintptr_t virtual_address,
                          uint64_t claim_id) {
    if (!state) return 0;
    VmRetainedPage* page = retained_find_node(state, virtual_address);
    if (!page || page->state != VM_PAGE_FAULTING
        || page->claim_id != claim_id) {
        return 0;
    }
    retained_unlink(state, page);
    vm_retained_node_release(page);
    return 1;
}

size_t vm_fault_page_cancel_range(VmAddressState* state, uintptr_t start,
                                  uintptr_t end) {
    if (!state || start >= end || state->faulting_count == 0) return 0;
    size_t cancelled = 0;
    if ((end - start) <= 16U * USER_PAGE_SIZE) {
        uintptr_t offset = start & (USER_PAGE_SIZE - 1U);
        uintptr_t va = start;
        if (offset != 0) {
            uintptr_t advance = USER_PAGE_SIZE - offset;
            if (advance >= end - start) return 0;
            va = start + advance;
        }
        while (va < end && state->faulting_count != 0) {
            VmRetainedPage* page = retained_find_node(state, va);
            if (page && page->state == VM_PAGE_FAULTING) {
                retained_unlink(state, page);
                vm_retained_node_release(page);
                cancelled++;
            }
            if (end - va <= USER_PAGE_SIZE) break;
            va += USER_PAGE_SIZE;
        }
        return cancelled;
    }

    VmRetainedPage* page = state->retained_pages;
    while (page && state->faulting_count != 0) {
        VmRetainedPage* next = page->next;
        if (page->state == VM_PAGE_FAULTING
            && page->virtual_address >= start
            && page->virtual_address < end) {
            retained_unlink(state, page);
            vm_retained_node_release(page);
            cancelled++;
        }
        page = next;
    }
    return cancelled;
}
