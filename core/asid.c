#include "asid.h"
#include "spinlock.h"

#ifndef NEVA_HOST_TEST
#include "physical_access.h"
#include "pmm.h"
#endif

#define ASID_RETIRING_SENTINEL ((AddressSpace*)(uintptr_t)1U)
#define ASID_DEFERRED_TAG      ((uint64_t)UINT16_MAX + 1ULL)

static inline uint64_t asid_make_cookie(uint64_t generation, uint16_t tag) {
    return (generation << 16) | (uint64_t)tag;
}

typedef struct {
    _Alignas(64) AddressSpace* active_space;
    AddressSpace* outgoing_space;
    uint64_t active_cookie;
    uintptr_t active_pgd_physical;
} AsidCpuState;

static AsidCpuState g_cpu_asid[MAX_CPUS];

static struct {
    _Alignas(64) uint64_t generation;
} g_asid_gen;

static struct {
    _Alignas(64) SpinLock lock;
    AddressSpace* kernel_space;
    AddressSpace** owners;
    uint16_t hw_limit;
    uint16_t next_asid;
} g_asid_ctrl;

static AddressSpace* g_asid_owners_static[ASID_USER_LIMIT + 1U];

static void asid_unlock(uint64_t flags) {
    spinlock_release(&g_asid_ctrl.lock);
    spinlock_irq_restore(flags);
}

static int asid_owned_locked(const AddressSpace* as) {
    uint64_t gen = __atomic_load_n(&g_asid_gen.generation, __ATOMIC_RELAXED);
    return as && as != g_asid_ctrl.kernel_space && as->asid > 0
        && as->asid <= g_asid_ctrl.hw_limit
        && as->asid_generation == gen
        && g_asid_ctrl.owners[as->asid] == as;
}

static int asid_space_active_on_any_cpu(const AddressSpace* as) {
    for (uint32_t cpu = 0; cpu < MAX_CPUS; cpu++) {
        if (__atomic_load_n(&g_cpu_asid[cpu].active_space, __ATOMIC_ACQUIRE)
                == as
            || __atomic_load_n(&g_cpu_asid[cpu].outgoing_space,
                               __ATOMIC_ACQUIRE) == as) {
            return 1;
        }
    }
    return 0;
}

static uint16_t asid_alloc_tag_locked(AddressSpace* as) {
    uint16_t limit = g_asid_ctrl.hw_limit;
    uint64_t gen = __atomic_load_n(&g_asid_gen.generation, __ATOMIC_RELAXED);
    for (uint32_t count = 0; count < limit; count++) {
        uint16_t tag = g_asid_ctrl.next_asid;
        g_asid_ctrl.next_asid = tag >= limit ? 1U : (uint16_t)(tag + 1U);
        if (g_asid_ctrl.owners[tag] != NULL) continue;
        __atomic_store_n(&g_asid_ctrl.owners[tag], as, __ATOMIC_RELEASE);
        as->asid = tag;
        as->asid_generation = gen;
        __atomic_store_n(&as->asid_cookie, asid_make_cookie(gen, tag),
                         __ATOMIC_RELEASE);
        return tag;
    }
    return 0;
}

#ifndef NEVA_HOST_TEST
static void asid_preserve_cpu_space_locked(AddressSpace* active,
                                           uint64_t new_gen) {
    if (!active || active == g_asid_ctrl.kernel_space
        || active->asid == 0 || active->asid > g_asid_ctrl.hw_limit) {
        return;
    }
    uint16_t tag = (uint16_t)active->asid;
    __atomic_store_n(&g_asid_ctrl.owners[tag], active, __ATOMIC_RELEASE);
    active->asid_generation = new_gen;
    __atomic_store_n(&active->asid_cookie, asid_make_cookie(new_gen, tag),
                     __ATOMIC_RELEASE);
}

static uint16_t asid_rollover_and_alloc_locked(AddressSpace* as) {
    uint64_t next_gen = __atomic_load_n(&g_asid_gen.generation,
                                        __ATOMIC_RELAXED) + 1ULL;
    if (next_gen == 0 || (next_gen >> 48) != 0) next_gen = 1ULL;
    // Publish the new generation with full sequential consistency BEFORE
    // scanning per-CPU active/outgoing spaces (Dekker pair with asid_activate).
    __atomic_store_n(&g_asid_gen.generation, next_gen, __ATOMIC_SEQ_CST);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);

    uint16_t limit = g_asid_ctrl.hw_limit;
    for (uint32_t tag = 1; tag <= limit; tag++) {
        if (g_asid_ctrl.owners[tag] != ASID_RETIRING_SENTINEL) {
            __atomic_store_n(&g_asid_ctrl.owners[tag], NULL, __ATOMIC_RELEASE);
        }
    }
    for (uint32_t cpu = 0; cpu < MAX_CPUS; cpu++) {
        AddressSpace* active = __atomic_load_n(&g_cpu_asid[cpu].active_space,
                                               __ATOMIC_ACQUIRE);
        AddressSpace* outgoing = __atomic_load_n(
            &g_cpu_asid[cpu].outgoing_space, __ATOMIC_ACQUIRE);
        asid_preserve_cpu_space_locked(active, next_gen);
        if (outgoing != active) {
            asid_preserve_cpu_space_locked(outgoing, next_gen);
        }
    }
    // Broadcast full TLBI so recycled ASIDs cannot alias stale translations.
    address_space_arch_invalidate_all();
    return asid_alloc_tag_locked(as);
}
#endif

void asid_pool_init(AddressSpace* kernel) {
    spinlock_init(&g_asid_ctrl.lock);
    g_asid_ctrl.kernel_space = kernel;
    g_asid_ctrl.owners = g_asid_owners_static;
    g_asid_ctrl.hw_limit = ASID_USER_LIMIT;
    g_asid_ctrl.next_asid = 1U;
    __atomic_store_n(&g_asid_gen.generation, 1ULL, __ATOMIC_RELEASE);
    for (uint32_t tag = 0; tag <= ASID_USER_LIMIT; tag++) {
        g_asid_owners_static[tag] = NULL;
    }
    for (uint32_t cpu = 0; cpu < MAX_CPUS; cpu++) {
        g_cpu_asid[cpu].active_space = NULL;
        g_cpu_asid[cpu].outgoing_space = NULL;
        g_cpu_asid[cpu].active_cookie = 0;
        g_cpu_asid[cpu].active_pgd_physical = 0;
    }
}

NevaStatus asid_pool_set_hardware_limit(uint16_t max_asid) {
    if (max_asid < ASID_USER_LIMIT) return NEVA_STATUS_INVALID_ARGUMENT;
    if (max_asid <= __atomic_load_n(&g_asid_ctrl.hw_limit, __ATOMIC_ACQUIRE)) {
        return NEVA_STATUS_OK;
    }
#ifdef NEVA_HOST_TEST
    return NEVA_STATUS_NOT_SUPPORTED;
#else
    size_t entries = (size_t)max_asid + 1U;
    size_t bytes = entries * sizeof(AddressSpace*);
    int order = 0;
    while (order <= BUDDY_MAX_ORDER && ((size_t)PAGE_SIZE << order) < bytes) {
        order++;
    }
    if (order > BUDDY_MAX_ORDER) return NEVA_STATUS_INVALID_ARGUMENT;
    uintptr_t table_pa = pmm_alloc_pages(order);
    if (!table_pa) return NEVA_STATUS_NO_MEMORY;
    AddressSpace** table = (AddressSpace**)physical_to_kernel(table_pa);
    if (!table) {
        pmm_free_pages(table_pa, order);
        return NEVA_STATUS_NO_MEMORY;
    }
    for (size_t i = 0; i < entries; i++) {
        table[i] = NULL;
    }
    uint64_t flags = spinlock_acquire_irqsave(&g_asid_ctrl.lock);
    if (max_asid > g_asid_ctrl.hw_limit) {
        for (uint32_t tag = 0; tag <= g_asid_ctrl.hw_limit; tag++) {
            table[tag] = g_asid_ctrl.owners[tag];
        }
        // Publish owners before raising hw_limit so lock-free readers loading
        // hw_limit (acquire) then owners (acquire) never index a smaller table.
        __atomic_store_n(&g_asid_ctrl.owners, table, __ATOMIC_RELEASE);
        __atomic_store_n(&g_asid_ctrl.hw_limit, max_asid, __ATOMIC_RELEASE);
        table_pa = 0;
    }
    asid_unlock(flags);
    if (table_pa) {
        pmm_free_pages(table_pa, order);
    }
    return NEVA_STATUS_OK;
#endif
}

NevaStatus asid_allocate(AddressSpace* as) {
    if (!as || as == g_asid_ctrl.kernel_space || !as->pgd
        || !as->pgd_physical) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint64_t flags = spinlock_acquire_irqsave(&g_asid_ctrl.lock);
    NevaStatus status = NEVA_STATUS_LIMIT_REACHED;
    if (as->asid != 0) {
        status = NEVA_STATUS_BAD_STATE;
    } else if (asid_alloc_tag_locked(as) != 0) {
        status = NEVA_STATUS_OK;
    }
#ifndef NEVA_HOST_TEST
    else {
        // Defer hardware ASID binding until activation, where generation
        // rollover safely recycles tags across >hw_limit concurrent spaces.
        as->asid = ASID_DEFERRED_TAG;
        as->asid_generation = 0;
        __atomic_store_n(&as->asid_cookie, 0ULL, __ATOMIC_RELEASE);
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

    AsidCpuState* slot = &g_cpu_asid[cpu];
    AddressSpace* kernel = g_asid_ctrl.kernel_space;

    // Fast path 1: kernel address space (empty TTBR0) — zero global lock.
    if (as == kernel) {
        if (as->asid != 0) return NEVA_STATUS_BAD_HANDLE;
        if (slot->active_space == as
            && slot->active_pgd_physical == as->pgd_physical) {
            return NEVA_STATUS_OK;
        }
        AddressSpace* prev = slot->active_space;
        __atomic_store_n(&slot->outgoing_space, prev, __ATOMIC_RELAXED);
        __atomic_store_n(&slot->active_space, as, __ATOMIC_RELEASE);
        __atomic_store_n(&slot->active_cookie, 0ULL, __ATOMIC_RELAXED);
        slot->active_pgd_physical = as->pgd_physical;
        asid_arch_activate(cpu, 0U, as->pgd_physical);
        __atomic_store_n(&slot->outgoing_space, NULL, __ATOMIC_RELEASE);
        return NEVA_STATUS_OK;
    }

    // Fast path 2: valid current-generation user ASID — zero global lock!
    uint64_t cookie = __atomic_load_n(&as->asid_cookie, __ATOMIC_ACQUIRE);
    uint64_t gen = __atomic_load_n(&g_asid_gen.generation, __ATOMIC_ACQUIRE);
    if (cookie != 0 && (cookie >> 16) == gen) {
        uint16_t tag = (uint16_t)(cookie & 0xFFFFU);
        uint16_t limit = __atomic_load_n(&g_asid_ctrl.hw_limit,
                                         __ATOMIC_ACQUIRE);
        AddressSpace** owners = __atomic_load_n(&g_asid_ctrl.owners,
                                                __ATOMIC_ACQUIRE);
        if (tag > 0 && tag <= limit
            && __atomic_load_n(&owners[tag], __ATOMIC_ACQUIRE) == as) {
            // Same-AS skip: already active on this CPU with the same cookie & PGD.
            if (slot->active_space == as && slot->active_cookie == cookie
                && slot->active_pgd_physical == as->pgd_physical) {
                return NEVA_STATUS_OK;
            }
            // Dekker publish: announce active_space + outgoing_space before
            // re-checking generation/cookie so rollover or retire cannot race.
            AddressSpace* prev = slot->active_space;
            __atomic_store_n(&slot->outgoing_space, prev, __ATOMIC_RELAXED);
            __atomic_store_n(&slot->active_space, as, __ATOMIC_RELAXED);
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            if (__atomic_load_n(&g_asid_gen.generation, __ATOMIC_ACQUIRE) == gen
                && __atomic_load_n(&as->asid_cookie, __ATOMIC_ACQUIRE) == cookie
                && __atomic_load_n(&owners[tag], __ATOMIC_ACQUIRE) == as) {
                __atomic_store_n(&slot->active_cookie, cookie,
                                 __ATOMIC_RELEASE);
                slot->active_pgd_physical = as->pgd_physical;
                asid_arch_activate(cpu, tag, as->pgd_physical);
                __atomic_store_n(&slot->outgoing_space, NULL, __ATOMIC_RELEASE);
                return NEVA_STATUS_OK;
            }
            __atomic_store_n(&slot->active_space, prev, __ATOMIC_RELEASE);
            __atomic_store_n(&slot->outgoing_space, NULL, __ATOMIC_RELEASE);
        }
    }

    // Slow path: rollover, deferred tag binding, or invalid/forged handle.
    uint64_t flags = spinlock_acquire_irqsave(&g_asid_ctrl.lock);
    NevaStatus status = NEVA_STATUS_BAD_HANDLE;
    if (asid_owned_locked(as)) {
        uint16_t tag = (uint16_t)as->asid;
        uint64_t cur_cookie = __atomic_load_n(&as->asid_cookie,
                                              __ATOMIC_RELAXED);
        AddressSpace* prev = slot->active_space;
        __atomic_store_n(&slot->outgoing_space, prev, __ATOMIC_RELAXED);
        __atomic_store_n(&slot->active_space, as, __ATOMIC_RELEASE);
        __atomic_store_n(&slot->active_cookie, cur_cookie, __ATOMIC_RELEASE);
        slot->active_pgd_physical = as->pgd_physical;
        asid_arch_activate(cpu, tag, as->pgd_physical);
        __atomic_store_n(&slot->outgoing_space, NULL, __ATOMIC_RELEASE);
        status = NEVA_STATUS_OK;
    }
#ifndef NEVA_HOST_TEST
    else if (as->asid != 0
             && as->asid_generation
                    != __atomic_load_n(&g_asid_gen.generation,
                                       __ATOMIC_RELAXED)) {
        uint16_t tag = asid_alloc_tag_locked(as);
        if (tag == 0) {
            tag = asid_rollover_and_alloc_locked(as);
        }
        if (tag != 0) {
            uint64_t cur_cookie = __atomic_load_n(&as->asid_cookie,
                                                  __ATOMIC_RELAXED);
            AddressSpace* prev = slot->active_space;
            __atomic_store_n(&slot->outgoing_space, prev, __ATOMIC_RELAXED);
            __atomic_store_n(&slot->active_space, as, __ATOMIC_RELEASE);
            __atomic_store_n(&slot->active_cookie, cur_cookie,
                             __ATOMIC_RELEASE);
            slot->active_pgd_physical = as->pgd_physical;
            asid_arch_activate(cpu, tag, as->pgd_physical);
            __atomic_store_n(&slot->outgoing_space, NULL, __ATOMIC_RELEASE);
            status = NEVA_STATUS_OK;
        }
    }
#endif
    asid_unlock(flags);
    return status;
}

NevaStatus asid_retire(AddressSpace* as) {
    if (!as || as == g_asid_ctrl.kernel_space) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint64_t flags = spinlock_acquire_irqsave(&g_asid_ctrl.lock);
    NevaStatus status = NEVA_STATUS_BAD_HANDLE;
    uint16_t retired_tag = 0;

    if (asid_owned_locked(as)) {
        if (asid_space_active_on_any_cpu(as)) {
            status = NEVA_STATUS_BUSY;
        } else {
            // Dekker fence: clear cookie first, fence, then re-verify no CPU
            // raced into lock-free asid_activate().
            uint64_t saved_cookie = as->asid_cookie;
            __atomic_store_n(&as->asid_cookie, 0ULL, __ATOMIC_SEQ_CST);
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            if (asid_space_active_on_any_cpu(as)) {
                __atomic_store_n(&as->asid_cookie, saved_cookie,
                                 __ATOMIC_RELEASE);
                status = NEVA_STATUS_BUSY;
            } else {
                retired_tag = (uint16_t)as->asid;
                __atomic_store_n(&g_asid_ctrl.owners[retired_tag],
                                 ASID_RETIRING_SENTINEL, __ATOMIC_RELEASE);
                as->asid = 0;
                as->asid_generation = 0;
                status = NEVA_STATUS_OK;
            }
        }
    }
#ifndef NEVA_HOST_TEST
    else if (as->asid != 0
             && as->asid_generation
                    != __atomic_load_n(&g_asid_gen.generation,
                                       __ATOMIC_RELAXED)) {
        if (asid_space_active_on_any_cpu(as)) {
            status = NEVA_STATUS_BUSY;
        } else {
            as->asid = 0;
            as->asid_generation = 0;
            __atomic_store_n(&as->asid_cookie, 0ULL, __ATOMIC_RELEASE);
            status = NEVA_STATUS_OK;
        }
    }
#endif
    asid_unlock(flags);

    if (retired_tag != 0) {
        asid_arch_invalidate(retired_tag, 0, 1);
        flags = spinlock_acquire_irqsave(&g_asid_ctrl.lock);
        __atomic_store_n(&g_asid_ctrl.owners[retired_tag], NULL,
                         __ATOMIC_RELEASE);
        asid_unlock(flags);
    }
    return status;
}

static NevaStatus asid_invalidate(AddressSpace* as, uintptr_t address,
                                  int whole_space) {
    // Order prior plain PTE clear/downgrade stores globally before observing
    // the current ASID generation and cookie (Dekker pair with rollover).
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (as && as != g_asid_ctrl.kernel_space) {
        uint64_t cookie = __atomic_load_n(&as->asid_cookie, __ATOMIC_ACQUIRE);
        uint64_t gen = __atomic_load_n(&g_asid_gen.generation,
                                       __ATOMIC_ACQUIRE);
        if (cookie != 0 && (cookie >> 16) == gen) {
            uint16_t tag = (uint16_t)(cookie & 0xFFFFU);
            uint16_t limit = __atomic_load_n(&g_asid_ctrl.hw_limit,
                                             __ATOMIC_ACQUIRE);
            AddressSpace** owners = __atomic_load_n(&g_asid_ctrl.owners,
                                                    __ATOMIC_ACQUIRE);
            if (tag > 0 && tag <= limit
                && __atomic_load_n(&owners[tag], __ATOMIC_ACQUIRE) == as) {
                asid_arch_invalidate(tag, address, whole_space);
                return NEVA_STATUS_OK;
            }
        }
    }

    uint64_t flags = spinlock_acquire_irqsave(&g_asid_ctrl.lock);
    NevaStatus status = NEVA_STATUS_BAD_HANDLE;
    uint16_t tag = 0;
    if (asid_owned_locked(as)) {
        tag = (uint16_t)as->asid;
        status = NEVA_STATUS_OK;
    }
#ifndef NEVA_HOST_TEST
    else if (as && as != g_asid_ctrl.kernel_space && as->asid != 0
             && as->asid_generation
                    != __atomic_load_n(&g_asid_gen.generation,
                                       __ATOMIC_RELAXED)) {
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
