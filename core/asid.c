#include "asid.h"
#include "spinlock.h"

#define ASID_RETIRING_SENTINEL ((AddressSpace*)(uintptr_t)1U)
#define ASID_DEFERRED_TAG      ((uint64_t)ASID_USER_LIMIT + 1ULL)

static SpinLock g_asid_lock;
static AddressSpace* g_kernel_space;
static AddressSpace* g_asid_owners[ASID_USER_LIMIT + 1U];
static AddressSpace* g_active_spaces[MAX_CPUS];
static uint16_t g_next_asid;
static uint64_t g_asid_generation;

static void asid_unlock(uint64_t flags) {
    spinlock_release(&g_asid_lock);
    spinlock_irq_restore(flags);
}

static int asid_owned_locked(const AddressSpace* as) {
    return as && as != g_kernel_space && as->asid > 0
        && as->asid <= ASID_USER_LIMIT
        && as->asid_generation == g_asid_generation
        && g_asid_owners[as->asid] == as;
}

static uint16_t asid_alloc_tag_locked(AddressSpace* as) {
    for (uint32_t count = 0; count < ASID_USER_LIMIT; count++) {
        uint16_t tag = g_next_asid;
        g_next_asid = tag == ASID_USER_LIMIT ? 1U : tag + 1U;
        if (g_asid_owners[tag] != NULL) continue;
        g_asid_owners[tag] = as;
        as->asid = tag;
        as->asid_generation = g_asid_generation;
        return tag;
    }
    return 0;
}

#ifndef NEVA_HOST_TEST
static uint16_t asid_rollover_and_alloc_locked(AddressSpace* as) {
    g_asid_generation++;
    if (g_asid_generation == 0) g_asid_generation = 1;

    for (uint32_t tag = 1; tag <= ASID_USER_LIMIT; tag++) {
        if (g_asid_owners[tag] != ASID_RETIRING_SENTINEL) {
            g_asid_owners[tag] = NULL;
        }
    }
    // Preserve hardware ASIDs currently installed on active CPUs in the new generation.
    for (uint32_t cpu = 0; cpu < MAX_CPUS; cpu++) {
        AddressSpace* active = g_active_spaces[cpu];
        if (active && active != g_kernel_space
            && active->asid > 0 && active->asid <= ASID_USER_LIMIT) {
            g_asid_owners[active->asid] = active;
            active->asid_generation = g_asid_generation;
        }
    }
    // Broadcast full TLBI so recycled ASIDs cannot alias stale translations.
    address_space_arch_invalidate_all();
    return asid_alloc_tag_locked(as);
}
#endif

void asid_pool_init(AddressSpace* kernel) {
    spinlock_init(&g_asid_lock);
    g_kernel_space = kernel;
    g_next_asid = 1;
    g_asid_generation = 1;
    for (uint32_t tag = 0; tag <= ASID_USER_LIMIT; tag++) g_asid_owners[tag] = NULL;
    for (uint32_t cpu = 0; cpu < MAX_CPUS; cpu++) g_active_spaces[cpu] = kernel;
}

NevaStatus asid_allocate(AddressSpace* as) {
    if (!as || as == g_kernel_space || !as->pgd || !as->pgd_physical) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint64_t flags = spinlock_acquire_irqsave(&g_asid_lock);
    NevaStatus status = NEVA_STATUS_LIMIT_REACHED;
    if (as->asid != 0) {
        status = NEVA_STATUS_BAD_STATE;
    } else if (asid_alloc_tag_locked(as) != 0) {
        status = NEVA_STATUS_OK;
    }
#ifndef NEVA_HOST_TEST
    else {
        // Defer hardware ASID binding until activation, where generation rollover
        // safely recycles tags across >255 concurrent address spaces.
        as->asid = ASID_DEFERRED_TAG;
        as->asid_generation = 0;
        status = NEVA_STATUS_OK;
    }
#endif
    asid_unlock(flags);
    return status;
}

NevaStatus asid_activate(AddressSpace* as, uint32_t cpu) {
    if (!as || !as->pgd || !as->pgd_physical || cpu >= MAX_CPUS) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint64_t flags = spinlock_acquire_irqsave(&g_asid_lock);
    NevaStatus status = NEVA_STATUS_BAD_HANDLE;
    if ((as == g_kernel_space && as->asid == 0) || asid_owned_locked(as)) {
        asid_arch_activate(cpu, (uint16_t)as->asid, as->pgd_physical);
        g_active_spaces[cpu] = as;
        status = NEVA_STATUS_OK;
    }
#ifndef NEVA_HOST_TEST
    else if (as != g_kernel_space && as->asid != 0
             && as->asid_generation != g_asid_generation) {
        uint16_t tag = asid_alloc_tag_locked(as);
        if (tag == 0) {
            tag = asid_rollover_and_alloc_locked(as);
        }
        if (tag != 0) {
            asid_arch_activate(cpu, tag, as->pgd_physical);
            g_active_spaces[cpu] = as;
            status = NEVA_STATUS_OK;
        }
    }
#endif
    asid_unlock(flags);
    return status;
}

NevaStatus asid_retire(AddressSpace* as) {
    if (!as || as == g_kernel_space) return NEVA_STATUS_INVALID_ARGUMENT;
    uint64_t flags = spinlock_acquire_irqsave(&g_asid_lock);
    NevaStatus status = NEVA_STATUS_BAD_HANDLE;
    uint16_t retired_tag = 0;

    if (asid_owned_locked(as)) {
        status = NEVA_STATUS_OK;
        for (uint32_t cpu = 0; cpu < MAX_CPUS; cpu++) {
            if (g_active_spaces[cpu] == as) {
                status = NEVA_STATUS_BUSY;
                break;
            }
        }
        if (status == NEVA_STATUS_OK) {
            // Reserve the slot with ASID_RETIRING_SENTINEL so the broadcast
            // TLB shootdown runs outside g_asid_lock without tag reuse.
            retired_tag = (uint16_t)as->asid;
            g_asid_owners[retired_tag] = ASID_RETIRING_SENTINEL;
            as->asid = 0;
            as->asid_generation = 0;
        }
    }
#ifndef NEVA_HOST_TEST
    else if (as->asid != 0 && as->asid_generation != g_asid_generation) {
        status = NEVA_STATUS_OK;
        for (uint32_t cpu = 0; cpu < MAX_CPUS; cpu++) {
            if (g_active_spaces[cpu] == as) {
                status = NEVA_STATUS_BUSY;
                break;
            }
        }
        if (status == NEVA_STATUS_OK) {
            as->asid = 0;
            as->asid_generation = 0;
        }
    }
#endif
    asid_unlock(flags);

    if (retired_tag != 0) {
        asid_arch_invalidate(retired_tag, 0, 1);
        flags = spinlock_acquire_irqsave(&g_asid_lock);
        g_asid_owners[retired_tag] = NULL;
        asid_unlock(flags);
    }
    return status;
}

static NevaStatus asid_invalidate(AddressSpace* as, uintptr_t address,
                                  int whole_space) {
    uint64_t flags = spinlock_acquire_irqsave(&g_asid_lock);
    NevaStatus status = NEVA_STATUS_BAD_HANDLE;
    uint16_t tag = 0;
    if (asid_owned_locked(as)) {
        tag = (uint16_t)as->asid;
        status = NEVA_STATUS_OK;
    }
#ifndef NEVA_HOST_TEST
    else if (as && as != g_kernel_space && as->asid != 0
             && as->asid_generation != g_asid_generation) {
        // Older-generation or deferred spaces have no valid TLB entries.
        status = NEVA_STATUS_OK;
    }
#endif
    asid_unlock(flags);

    if (tag != 0) {
        asid_arch_invalidate(tag, address, whole_space);
    }
    return status;
}

NevaStatus asid_invalidate_page(AddressSpace* as, uintptr_t address) {
    return asid_invalidate(as, address, 0);
}

NevaStatus asid_invalidate_space(AddressSpace* as) {
    return asid_invalidate(as, 0, 1);
}
