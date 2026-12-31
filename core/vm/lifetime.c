#include "vm_internal.h"

#include "spinlock.h"

void vm_address_state_init(VmAddressState* state) {
    if (!state) return;
    vm_area_map_init(&state->areas);
    state->quota = (VmQuota){ 0 };
    state->areas.quota = &state->quota;
    state->areas.owner_state = state;
    state->retained_pages = NULL;
    for (size_t i = 0; i < VM_RETAINED_INLINE_BUCKETS; i++) {
        state->retained_inline_buckets[i] = NULL;
    }
    state->retained_buckets = state->retained_inline_buckets;
    state->retained_bucket_mask = VM_RETAINED_INLINE_BUCKETS - 1U;
    state->retained_count = 0;
    state->faulting_count = 0;
    state->retained_min_va = UINTPTR_MAX;
    state->retained_max_va = 0U;
    spinlock_init(&state->lock);
    spinlock_init(&state->lifetime_lock);
    state->lifetime_state = 1U;
}

NevaStatus vm_address_pin(VmAddressState* state) {
    if (!state) return NEVA_STATUS_INVALID_ARGUMENT;

    uint32_t cur = __atomic_load_n(&state->lifetime_state, __ATOMIC_ACQUIRE);
    for (;;) {
        uint32_t refs = cur & VM_ADDRESS_REF_MASK;
        if ((cur & VM_ADDRESS_DESTROYING) != 0 || refs == 0) {
            return NEVA_STATUS_NOT_FOUND;
        }
        if (refs == VM_ADDRESS_REF_MASK) {
            return NEVA_STATUS_OVERFLOW;
        }
        if (__atomic_compare_exchange_n(&state->lifetime_state, &cur, cur + 1U,
                                        1, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            return NEVA_STATUS_OK;
        }
    }
}

void vm_address_unpin(VmAddressState* state) {
    if (!state) return;

    uint32_t cur = __atomic_load_n(&state->lifetime_state, __ATOMIC_ACQUIRE);
    for (;;) {
        if ((cur & VM_ADDRESS_REF_MASK) <= 1U) {
            return;
        }
        if (__atomic_compare_exchange_n(&state->lifetime_state, &cur, cur - 1U,
                                        1, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            return;
        }
    }
}

NevaStatus vm_address_begin_destroy(VmAddressState* state) {
    if (!state) return NEVA_STATUS_INVALID_ARGUMENT;

    uint32_t cur = __atomic_load_n(&state->lifetime_state, __ATOMIC_ACQUIRE);
    for (;;) {
        uint32_t refs = cur & VM_ADDRESS_REF_MASK;
        if (refs == 0) {
            return NEVA_STATUS_NOT_FOUND;
        }
        uint32_t next = cur | VM_ADDRESS_DESTROYING;
        if (next == cur) {
            return refs == 1U ? NEVA_STATUS_OK : NEVA_STATUS_BUSY;
        }
        if (__atomic_compare_exchange_n(&state->lifetime_state, &cur, next,
                                        1, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            return refs == 1U ? NEVA_STATUS_OK : NEVA_STATUS_BUSY;
        }
    }
}

NevaStatus vm_address_finish_destroy(VmAddressState* state) {
    if (!state) return NEVA_STATUS_INVALID_ARGUMENT;

    uint32_t cur = __atomic_load_n(&state->lifetime_state, __ATOMIC_ACQUIRE);
    for (;;) {
        if ((cur & VM_ADDRESS_REF_MASK) == 0) {
            return NEVA_STATUS_NOT_FOUND;
        }
        if (cur != (VM_ADDRESS_DESTROYING | 1U)) {
            return NEVA_STATUS_BUSY;
        }
        if (__atomic_compare_exchange_n(&state->lifetime_state, &cur, 0U,
                                        1, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            break;
        }
    }
    vm_area_map_destroy(&state->areas);
    if (state->retained_buckets != NULL
        && state->retained_buckets != state->retained_inline_buckets) {
        vm_retained_table_release(state->retained_buckets);
    }
    state->retained_buckets = state->retained_inline_buckets;
    state->retained_bucket_mask = VM_RETAINED_INLINE_BUCKETS - 1U;
    state->retained_count = 0;
    state->faulting_count = 0;
    state->retained_min_va = UINTPTR_MAX;
    state->retained_max_va = 0U;
    vm_area_backing_reap_deferred();
    return NEVA_STATUS_OK;
}

uint64_t vm_address_lock(VmAddressState* state) {
    return spinlock_acquire_irqsave(&state->lock);
}

void vm_address_unlock(VmAddressState* state, uint64_t irq_state) {
    spinlock_release(&state->lock);
    spinlock_irq_restore(irq_state);
}

int vm_address_executable(VmAddressState* state, uintptr_t address) {
    if (!state || address >= USER_STACK_TOP
        || vm_address_pin(state) != NEVA_STATUS_OK) {
        return 0;
    }
    uint64_t flags = vm_address_lock(state);
    const VmArea* area = vm_area_find(&state->areas, address);
    int executable = area && area->kind != VM_AREA_GUARD
        && (area->prot & VM_PROT_EXEC) != 0;
    vm_address_unlock(state, flags);
    vm_address_unpin(state);
    return executable;
}
