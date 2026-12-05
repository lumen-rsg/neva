#include "vm_internal.h"

NevaStatus vm_retained_reserve(size_t count,
                               VmRetainedReservation* reservation) {
    if (!reservation || reservation->nodes || reservation->count != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    for (size_t i = 0; i < count; i++) {
        VmRetainedPage* node = vm_retained_node_acquire();
        if (!node) {
            vm_retained_cancel(reservation);
            return NEVA_STATUS_NO_MEMORY;
        }
        node->next = reservation->nodes;
        reservation->nodes = node;
        reservation->count++;
    }
    return NEVA_STATUS_OK;
}

void vm_retained_cancel(VmRetainedReservation* reservation) {
    if (!reservation) return;
    while (reservation->nodes) {
        VmRetainedPage* next = reservation->nodes->next;
        vm_retained_node_release(reservation->nodes);
        reservation->nodes = next;
    }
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
    VmRetainedPage** link = &state->retained_pages;
    while (*link && (*link)->virtual_address < virtual_address) {
        link = &(*link)->next;
    }
    if (*link && (*link)->virtual_address == virtual_address) {
        return NEVA_STATUS_ALREADY_EXISTS;
    }
    VmRetainedPage* node = reservation->nodes;
    reservation->nodes = node->next;
    reservation->count--;
    node->virtual_address = virtual_address;
    node->physical_address = physical_address;
    node->state = VM_PAGE_RETAINED;
    node->next = *link;
    *link = node;
    return NEVA_STATUS_OK;
}

uintptr_t vm_retained_find(const VmAddressState* state,
                           uintptr_t virtual_address) {
    if (!state) return 0;
    for (const VmRetainedPage* page = state->retained_pages;
         page && page->virtual_address <= virtual_address; page = page->next) {
        if (page->virtual_address == virtual_address) {
            return page->state == VM_PAGE_RETAINED
                ? page->physical_address : 0;
        }
    }
    return 0;
}

uintptr_t vm_retained_take(VmAddressState* state, uintptr_t virtual_address) {
    if (!state) return 0;
    VmRetainedPage** link = &state->retained_pages;
    while (*link && (*link)->virtual_address < virtual_address) {
        link = &(*link)->next;
    }
    if (!*link || (*link)->virtual_address != virtual_address
        || (*link)->state != VM_PAGE_RETAINED) {
        return 0;
    }
    VmRetainedPage* page = *link;
    uintptr_t physical = page->physical_address;
    *link = page->next;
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
    VmRetainedPage** link = &state->retained_pages;
    while (*link && (*link)->virtual_address < virtual_address) {
        link = &(*link)->next;
    }
    if (*link && (*link)->virtual_address == virtual_address) {
        return NEVA_STATUS_BUSY;
    }
    VmRetainedPage* page = vm_retained_node_acquire();
    if (!page) return NEVA_STATUS_NO_MEMORY;
    page->virtual_address = virtual_address;
    page->physical_address = 0;
    page->claim_id++;
    if (page->claim_id == 0) page->claim_id++;
    page->state = VM_PAGE_FAULTING;
    page->next = *link;
    *link = page;
    *claim_id = page->claim_id;
    return NEVA_STATUS_OK;
}

int vm_fault_page_release(VmAddressState* state, uintptr_t virtual_address,
                          uint64_t claim_id) {
    if (!state) return 0;
    VmRetainedPage** link = &state->retained_pages;
    while (*link && (*link)->virtual_address < virtual_address) {
        link = &(*link)->next;
    }
    if (!*link || (*link)->virtual_address != virtual_address
        || (*link)->state != VM_PAGE_FAULTING
        || (*link)->claim_id != claim_id) {
        return 0;
    }
    VmRetainedPage* page = *link;
    *link = page->next;
    vm_retained_node_release(page);
    return 1;
}

size_t vm_fault_page_cancel_range(VmAddressState* state, uintptr_t start,
                                  uintptr_t end) {
    if (!state || start >= end) return 0;
    size_t cancelled = 0;
    VmRetainedPage** link = &state->retained_pages;
    while (*link) {
        VmRetainedPage* page = *link;
        if (page->virtual_address >= end) break;
        if (page->virtual_address < start
            || page->state != VM_PAGE_FAULTING) {
            link = &page->next;
            continue;
        }
        *link = page->next;
        vm_retained_node_release(page);
        cancelled++;
    }
    return cancelled;
}
