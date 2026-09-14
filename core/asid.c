#include "asid.h"
#include "spinlock.h"

static SpinLock g_asid_lock;
static AddressSpace* g_kernel_space;
static AddressSpace* g_asid_owners[ASID_USER_LIMIT + 1U];
static AddressSpace* g_active_spaces[MAX_CPUS];
static uint16_t g_next_asid;

static void asid_unlock(uint64_t flags) {
    spinlock_release(&g_asid_lock);
    spinlock_irq_restore(flags);
}

static int asid_owned_locked(const AddressSpace* as) {
    return as && as != g_kernel_space && as->asid > 0
        && as->asid <= ASID_USER_LIMIT && g_asid_owners[as->asid] == as;
}

void asid_pool_init(AddressSpace* kernel) {
    spinlock_init(&g_asid_lock);
    g_kernel_space = kernel;
    g_next_asid = 1;
    for (uint32_t tag = 0; tag <= ASID_USER_LIMIT; tag++) g_asid_owners[tag] = NULL;
    for (uint32_t cpu = 0; cpu < MAX_CPUS; cpu++) g_active_spaces[cpu] = kernel;
}

NevaStatus asid_allocate(AddressSpace* as) {
    if (!as || as == g_kernel_space || !as->pgd || !as->pgd_physical) return NEVA_STATUS_INVALID_ARGUMENT;
    uint64_t flags = spinlock_acquire_irqsave(&g_asid_lock);
    NevaStatus status = NEVA_STATUS_LIMIT_REACHED;
    if (as->asid != 0) {
        status = NEVA_STATUS_BAD_STATE;
    } else {
        for (uint32_t count = 0; count < ASID_USER_LIMIT; count++) {
            uint16_t tag = g_next_asid;
            g_next_asid = tag == ASID_USER_LIMIT ? 1U : tag + 1U;
            if (g_asid_owners[tag]) continue;
            g_asid_owners[tag] = as;
            as->asid = tag;
            status = NEVA_STATUS_OK;
            break;
        }
    }
    asid_unlock(flags);
    return status;
}

NevaStatus asid_activate(AddressSpace* as, uint32_t cpu) {
    if (!as || !as->pgd || !as->pgd_physical || cpu >= MAX_CPUS) return NEVA_STATUS_INVALID_ARGUMENT;
    uint64_t flags = spinlock_acquire_irqsave(&g_asid_lock);
    NevaStatus status = NEVA_STATUS_BAD_HANDLE;
    if ((as == g_kernel_space && as->asid == 0) || asid_owned_locked(as)) {
        // Installation and active-owner publication are one transaction. A
        // remote retire cannot release either tag halfway through TTBR0/ISB.
        asid_arch_activate(cpu, (uint16_t)as->asid, as->pgd_physical);
        g_active_spaces[cpu] = as;
        status = NEVA_STATUS_OK;
    }
    asid_unlock(flags);
    return status;
}

NevaStatus asid_retire(AddressSpace* as) {
    if (!as || as == g_kernel_space) return NEVA_STATUS_INVALID_ARGUMENT;
    uint64_t flags = spinlock_acquire_irqsave(&g_asid_lock);
    NevaStatus status = NEVA_STATUS_BAD_HANDLE;
    if (asid_owned_locked(as)) {
        status = NEVA_STATUS_OK;
        for (uint32_t cpu = 0; cpu < MAX_CPUS; cpu++) {
            if (g_active_spaces[cpu] == as) {
                status = NEVA_STATUS_BUSY;
                break;
            }
        }
        if (status == NEVA_STATUS_OK) {
            // No CPU can refill under this owner, and VM pins have drained.
            // Complete the broadcast before publishing the tag as reusable.
            asid_arch_invalidate((uint16_t)as->asid, 0, 1);
            g_asid_owners[as->asid] = NULL;
            as->asid = 0;
        }
    }
    asid_unlock(flags);
    return status;
}

static NevaStatus asid_invalidate(AddressSpace* as, uintptr_t address, int whole_space) {
    uint64_t flags = spinlock_acquire_irqsave(&g_asid_lock);
    NevaStatus status = NEVA_STATUS_BAD_HANDLE;
    if (asid_owned_locked(as)) {
        asid_arch_invalidate((uint16_t)as->asid, address, whole_space);
        status = NEVA_STATUS_OK;
    }
    asid_unlock(flags);
    return status;
}

NevaStatus asid_invalidate_page(AddressSpace* as, uintptr_t address) {
    return asid_invalidate(as, address, 0);
}

NevaStatus asid_invalidate_space(AddressSpace* as) {
    return asid_invalidate(as, 0, 1);
}
