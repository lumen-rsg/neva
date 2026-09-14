// The real lifetime protocol runs against a TLB model that deliberately keeps
// translations across TTBR writes, unlike a debugger/emulator flush shortcut.
#include "asid.h"

#include <assert.h>
#include <pthread.h>
#include <stdio.h>

#define STRESS_ROUNDS 1024U

static AddressSpace g_kernel;
static uint64_t g_roots[ASID_USER_LIMIT + 2U];
static uint64_t g_stress_roots[MAX_CPUS][STRESS_ROUNDS];
static uint64_t* g_tlb[MAX_CPUS][ASID_USER_LIMIT + 1U];
static uint16_t g_hardware_tags[MAX_CPUS];
static uint64_t* g_hardware_roots[MAX_CPUS];
static uint32_t g_invalidations;
static uint16_t g_last_invalidated;
static uintptr_t g_last_page;

void asid_arch_activate(uint32_t cpu, uint16_t tag, uintptr_t pgd_physical) {
    uint64_t* pgd = (uint64_t*)(pgd_physical + 0x10000000UL);
    assert(cpu < MAX_CPUS && tag <= ASID_USER_LIMIT && pgd);
    uintptr_t root = (uintptr_t)pgd;
    assert((root >= (uintptr_t)g_roots && root < (uintptr_t)g_roots + sizeof(g_roots))
        || (root >= (uintptr_t)g_stress_roots && root < (uintptr_t)g_stress_roots + sizeof(g_stress_roots)));
    // A same-tag translation for another PGD is observable corruption. Merely
    // writing TTBR0 must never make this negative check pass by clearing it.
    assert(!g_tlb[cpu][tag] || g_tlb[cpu][tag] == pgd);
    g_hardware_tags[cpu] = tag;
    g_hardware_roots[cpu] = pgd;
    g_tlb[cpu][tag] = pgd;
}

void asid_arch_invalidate(uint16_t tag, uintptr_t address, int whole_space) {
    assert(tag > 0 && tag <= ASID_USER_LIMIT);
    g_invalidations++;
    g_last_invalidated = tag;
    g_last_page = whole_space ? UINTPTR_MAX : address;
    for (uint32_t cpu = 0; cpu < MAX_CPUS; cpu++) g_tlb[cpu][tag] = NULL;
}

static void remote_refill(uint32_t cpu) {
    // A remote CPU can refill after a broadcast while it keeps its old TTBR0.
    // Keeping that owner's tag reserved is what prevents the original race.
    g_tlb[cpu][g_hardware_tags[cpu]] = g_hardware_roots[cpu];
}

static void test_exhaustion_and_remote_owner(void) {
    AddressSpace spaces[ASID_USER_LIMIT] = { 0 };
    AddressSpace extra = {
        .pgd = &g_roots[ASID_USER_LIMIT],
        .pgd_physical = (uintptr_t)&g_roots[ASID_USER_LIMIT] - 0x10000000UL,
    };
    int seen[ASID_USER_LIMIT + 1U] = { 0 };
    for (uint32_t i = 0; i < ASID_USER_LIMIT; i++) {
        spaces[i].pgd = &g_roots[i];
        spaces[i].pgd_physical = (uintptr_t)spaces[i].pgd - 0x10000000UL;
        assert(asid_allocate(&spaces[i]) == NEVA_STATUS_OK);
        assert(spaces[i].asid > 0 && spaces[i].asid <= ASID_USER_LIMIT);
        assert(!seen[spaces[i].asid]++);
    }
    assert(asid_allocate(&spaces[0]) == NEVA_STATUS_BAD_STATE);
    assert(asid_activate(&spaces[0], 0) == NEVA_STATUS_OK);
    assert(asid_activate(&spaces[0], 1) == NEVA_STATUS_OK);
    uint16_t pinned_tag = (uint16_t)spaces[0].asid;
    uint32_t invalidations = g_invalidations;
    assert(asid_allocate(&extra) == NEVA_STATUS_LIMIT_REACHED && extra.asid == 0);
    assert(g_invalidations == invalidations && spaces[0].asid == pinned_tag);
    assert(asid_retire(&spaces[0]) == NEVA_STATUS_BUSY);
    assert(asid_activate(&g_kernel, 0) == NEVA_STATUS_OK);
    assert(asid_retire(&spaces[0]) == NEVA_STATUS_BUSY);
    assert(spaces[0].asid == pinned_tag && g_invalidations == invalidations);

    // Leave one long-lived owner active remotely across more than two complete
    // scans of the eight-bit tag namespace. Only the retired slot is available.
    AddressSpace* old = &spaces[ASID_USER_LIMIT - 1U];
    uint16_t reused_tag = (uint16_t)old->asid;
    assert(asid_activate(old, 2) == NEVA_STATUS_OK);
    assert(asid_activate(&g_kernel, 2) == NEVA_STATUS_OK);
    for (uint32_t i = 0; i < 768; i++) {
        assert(asid_retire(old) == NEVA_STATUS_OK);
        assert(g_last_invalidated == reused_tag && g_last_page == UINTPTR_MAX);
        AddressSpace* next = old == &extra ? &spaces[ASID_USER_LIMIT - 1U] : &extra;
        assert(asid_allocate(next) == NEVA_STATUS_OK && next->asid == reused_tag);
        remote_refill(1);
        assert(spaces[0].asid == pinned_tag && next->asid != pinned_tag);
        assert(asid_activate(next, 2) == NEVA_STATUS_OK);
        assert(asid_retire(next) == NEVA_STATUS_BUSY);
        assert(asid_activate(&g_kernel, 2) == NEVA_STATUS_OK);
        old = next;
    }
    assert(asid_invalidate_page(&spaces[0], 0x12345000) == NEVA_STATUS_OK);
    assert(g_last_invalidated == pinned_tag && g_last_page == 0x12345000);
    assert(!g_tlb[1][pinned_tag]);
    remote_refill(1);
    assert(asid_invalidate_space(&spaces[0]) == NEVA_STATUS_OK);
    assert(g_last_invalidated == pinned_tag && !g_tlb[1][pinned_tag]);

    AddressSpace forged = {
        .pgd = &g_roots[0],
        .pgd_physical = (uintptr_t)&g_roots[0] - 0x10000000UL,
        .asid = pinned_tag,
    };
    assert(asid_activate(&forged, 3) == NEVA_STATUS_BAD_HANDLE);
    assert(asid_retire(&forged) == NEVA_STATUS_BAD_HANDLE);
    assert(asid_invalidate_space(&forged) == NEVA_STATUS_BAD_HANDLE);
    assert(asid_activate(&spaces[0], MAX_CPUS) == NEVA_STATUS_INVALID_ARGUMENT);
    assert(asid_retire(&g_kernel) == NEVA_STATUS_INVALID_ARGUMENT);
    assert(asid_activate(&g_kernel, 1) == NEVA_STATUS_OK);
    for (uint32_t i = 0; i < ASID_USER_LIMIT - 1U; i++) {
        assert(asid_retire(&spaces[i]) == NEVA_STATUS_OK);
        assert(spaces[i].asid == 0);
        assert(asid_activate(&spaces[i], 0) == NEVA_STATUS_BAD_HANDLE);
        assert(asid_retire(&spaces[i]) == NEVA_STATUS_BAD_HANDLE);
    }
    assert(asid_retire(old) == NEVA_STATUS_OK);
}

static void* stress_cpu(void* argument) {
    uint32_t cpu = *(uint32_t*)argument;
    for (uint32_t round = 0; round < STRESS_ROUNDS; round++) {
        AddressSpace as = { .pgd = &g_stress_roots[cpu][round],
                            .pgd_physical = (uintptr_t)&g_stress_roots[cpu][round] - 0x10000000UL };
        assert(asid_allocate(&as) == NEVA_STATUS_OK);
        assert(asid_activate(&as, cpu) == NEVA_STATUS_OK);
        assert(asid_retire(&as) == NEVA_STATUS_BUSY);
        assert(asid_invalidate_page(&as, 0x10000) == NEVA_STATUS_OK);
        // This covers exec-style replacement and scheduler migration through
        // the same installation protocol used by the production MMU wrapper.
        assert(asid_activate(&g_kernel, cpu) == NEVA_STATUS_OK);
        assert(asid_retire(&as) == NEVA_STATUS_OK && as.asid == 0);
    }
    return NULL;
}

int main(void) {
    g_kernel.pgd = &g_roots[ASID_USER_LIMIT + 1U];
    g_kernel.pgd_physical = (uintptr_t)g_kernel.pgd - 0x10000000UL;
    asid_pool_init(&g_kernel);
    for (uint32_t cpu = 0; cpu < MAX_CPUS; cpu++) {
        assert(asid_activate(&g_kernel, cpu) == NEVA_STATUS_OK);
    }
    assert(asid_allocate(NULL) == NEVA_STATUS_INVALID_ARGUMENT);
    assert(asid_allocate(&g_kernel) == NEVA_STATUS_INVALID_ARGUMENT);
    test_exhaustion_and_remote_owner();

    pthread_t workers[MAX_CPUS];
    uint32_t cpus[MAX_CPUS];
    for (uint32_t cpu = 0; cpu < MAX_CPUS; cpu++) {
        cpus[cpu] = cpu;
        assert(pthread_create(&workers[cpu], NULL, stress_cpu, &cpus[cpu]) == 0);
    }
    for (uint32_t cpu = 0; cpu < MAX_CPUS; cpu++) {
        assert(pthread_join(workers[cpu], NULL) == 0);
    }
    puts("ASID lifetime: exhaustion, remote refill, reuse, invalidation and SMP stress PASS");
    return 0;
}
