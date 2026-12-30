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
    spinlock_init(&state->lock);
    spinlock_init(&state->lifetime_lock);
    state->lifetime_state = 1U;
}

NevaStatus vm_address_pin(VmAddressState* state) {
    if (!state) return NEVA_STATUS_INVALID_ARGUMENT;

    uint64_t irq_state = spinlock_acquire_irqsave(&state->lifetime_lock);
    uint32_t refs = state->lifetime_state & VM_ADDRESS_REF_MASK;
    NevaStatus status = NEVA_STATUS_OK;
    if ((state->lifetime_state & VM_ADDRESS_DESTROYING) != 0 || refs == 0) {
        status = NEVA_STATUS_NOT_FOUND;
    } else if (refs == VM_ADDRESS_REF_MASK) {
        status = NEVA_STATUS_OVERFLOW;
    } else {
        state->lifetime_state++;
    }
    spinlock_release(&state->lifetime_lock);
    spinlock_irq_restore(irq_state);
    return status;
}

void vm_address_unpin(VmAddressState* state) {
    if (!state) return;

    uint64_t irq_state = spinlock_acquire_irqsave(&state->lifetime_lock);
    if ((state->lifetime_state & VM_ADDRESS_REF_MASK) > 1) {
        state->lifetime_state--;
    }
    spinlock_release(&state->lifetime_lock);
    spinlock_irq_restore(irq_state);
}

NevaStatus vm_address_begin_destroy(VmAddressState* state) {
    if (!state) return NEVA_STATUS_INVALID_ARGUMENT;

    uint64_t irq_state = spinlock_acquire_irqsave(&state->lifetime_lock);
    uint32_t refs = state->lifetime_state & VM_ADDRESS_REF_MASK;
    NevaStatus status;
    if (refs == 0) {
        status = NEVA_STATUS_NOT_FOUND;
    } else {
        state->lifetime_state |= VM_ADDRESS_DESTROYING;
        status = refs == 1 ? NEVA_STATUS_OK : NEVA_STATUS_BUSY;
    }
    spinlock_release(&state->lifetime_lock);
    spinlock_irq_restore(irq_state);
    return status;
}

NevaStatus vm_address_finish_destroy(VmAddressState* state) {
    if (!state) return NEVA_STATUS_INVALID_ARGUMENT;

    uint64_t irq_state = spinlock_acquire_irqsave(&state->lifetime_lock);
    NevaStatus status = NEVA_STATUS_OK;
    if ((state->lifetime_state & VM_ADDRESS_REF_MASK) == 0) {
        status = NEVA_STATUS_NOT_FOUND;
    } else if (state->lifetime_state != (VM_ADDRESS_DESTROYING | 1U)) {
        status = NEVA_STATUS_BUSY;
    } else {
        state->lifetime_state = 0;
    }
    spinlock_release(&state->lifetime_lock);
    spinlock_irq_restore(irq_state);
    if (status != NEVA_STATUS_OK) return status;
    vm_area_map_destroy(&state->areas);
    if (state->retained_buckets != NULL
        && state->retained_buckets != state->retained_inline_buckets) {
        vm_retained_table_release(state->retained_buckets);
    }
    state->retained_buckets = state->retained_inline_buckets;
    state->retained_bucket_mask = VM_RETAINED_INLINE_BUCKETS - 1U;
    state->retained_count = 0;
    state->faulting_count = 0;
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
