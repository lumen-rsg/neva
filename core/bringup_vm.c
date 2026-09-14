#include "boot_vm.h"
#include "boot_mmu.h"
#include "boot_irq.h"
#include "asid.h"
#include "pmm.h"

// PGD[1] is outside the diagnostic identity mappings, including high RK3588 RAM.
#define TEST_VA (1ULL << 39)
#define GLOBAL_VA (TEST_VA + PAGE_SIZE)
#define TEST_ROUNDS ASID_USER_LIMIT
// The bootstrap MAIR uses attr0 for normal WB; permissions match kernel leaves.
#define TEST_FLAGS ((PTE_KERNEL_RW | PTE_TABLE | PTE_NG) & ~(7ULL << 2))

static AddressSpace g_kernel, g_spaces[2];
static uintptr_t g_tables[2][4], g_pages[5];
static uint32_t g_stages[BOOT_IRQ_CPUS], g_failed, g_cpus, g_reused, g_retire_reused;
static uint8_t g_seen[ASID_USER_LIMIT + 1], g_retire_seen[ASID_USER_LIMIT + 1];
static size_t g_free_before;
static int g_initialized;

static uint64_t counter(void) {
    uint64_t value;
    __asm__ volatile("isb; mrs %0, cntpct_el0" : "=r"(value));
    return value;
}

static int rendezvous(uint32_t cpu, uint32_t* stage) {
    __atomic_store_n(&g_stages[cpu], ++*stage, __ATOMIC_RELEASE);
    uint64_t frequency;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
    uint64_t begin = counter();
    for (;;) {
        int ready = 1;
        if (__atomic_load_n(&g_failed, __ATOMIC_ACQUIRE)) return -1;
        for (uint32_t i = 0; i < g_cpus; i++) {
            if (__atomic_load_n(&g_stages[i], __ATOMIC_ACQUIRE) < *stage) ready = 0;
        }
        if (ready) return 0;
        if (counter() - begin > frequency * 5) return -1;
        __asm__ volatile("yield");
    }
}

static uint64_t pattern(uint32_t round, uint32_t page, uint32_t word) {
    return 0xC0FE000000000000ULL | ((uint64_t)round << 32) | ((uint64_t)page << 16) | word;
}

static uint64_t* leaf(uint32_t space, uint32_t index) {
    return &((uint64_t*)g_tables[space][3])[index];
}

static void publish_leaf(uint32_t space, uint32_t index, uintptr_t physical, uint64_t flags) {
    __atomic_store_n(leaf(space, index), physical ? physical | flags : 0, __ATOMIC_RELEASE);
}

static int check_word(uintptr_t address, uint32_t cpu, uint32_t round, uint32_t page) {
    return ((volatile uint64_t*)address)[cpu] == pattern(round, page, cpu) ? 0 : -1;
}

int boot_vm_prepare(uint32_t cpus) {
    const uint64_t* root = boot_mmu_root();
    if (!root || root[1] || !cpus || cpus > BOOT_IRQ_CPUS) return -1;
    g_cpus = cpus;
    g_reused = 0;
    g_retire_reused = 0;
    g_failed = 0;
    g_free_before = pmm_free_count();
    for (uint32_t cpu = 0; cpu < BOOT_IRQ_CPUS; cpu++) g_stages[cpu] = 0;
    for (uint32_t tag = 0; tag <= ASID_USER_LIMIT; tag++) {
        g_seen[tag] = 0;
        g_retire_seen[tag] = 0;
    }
    if (!g_initialized) {
        g_kernel.pgd = (uint64_t*)root;
        g_kernel.pgd_physical = (uintptr_t)root;
        asid_pool_init(&g_kernel);
        g_initialized = 1;
    }
    for (uint32_t space = 0; space < 2; space++) {
        if (g_spaces[space].asid) return -1;
        for (uint32_t level = 0; level < 4; level++) {
            g_tables[space][level] = pmm_alloc_page();
            if (!g_tables[space][level]) return -1;
            uint64_t* table = (uint64_t*)g_tables[space][level];
            for (uint32_t i = 0; i < 512; i++) table[i] = level == 0 ? root[i] : 0;
        }
        ((uint64_t*)g_tables[space][0])[1] = g_tables[space][1] | 3U;
        ((uint64_t*)g_tables[space][1])[0] = g_tables[space][2] | 3U;
        ((uint64_t*)g_tables[space][2])[0] = g_tables[space][3] | 3U;
        g_spaces[space].pgd = (uint64_t*)g_tables[space][0];
        g_spaces[space].pgd_physical = g_tables[space][0];
    }
    for (uint32_t i = 0; i < 5; i++) {
        g_pages[i] = pmm_alloc_page();
        if (!g_pages[i]) return -1;
    }
    return 0;
}

static int run_cpu(uint32_t cpu, BootVmFaultProbe probe) {
    uint32_t stage = 0;
    for (uint32_t round = 0; round < TEST_ROUNDS; round++) {
        uint32_t first = round & 1U, second = first ^ 1U;
        uint32_t mutator = round % g_cpus;
        if (cpu == 0) {
            for (uint32_t page = 0; page < 5; page++) {
                for (uint32_t word = 0; word < PAGE_SIZE / 8; word++)
                    ((uint64_t*)g_pages[page])[word] = pattern(round, page, word);
            }
            for (uint32_t space = 0; space < 2; space++) {
                if (asid_allocate(&g_spaces[space]) != NEVA_STATUS_OK) return -1;
                uint16_t tag = (uint16_t)g_spaces[space].asid;
                if (g_seen[tag]) g_reused++;
                g_seen[tag] = 1;
                publish_leaf(space, 0, g_pages[space ? second : first], TEST_FLAGS);
                publish_leaf(space, 1, g_pages[3], TEST_FLAGS & ~PTE_NG);
            }
        }
        if (rendezvous(cpu, &stage) < 0) return -1;
        // Populate both non-global translations at the same VA with distinct tags.
        if (asid_activate(&g_spaces[1], cpu) != NEVA_STATUS_OK
            || check_word(TEST_VA, cpu, round, second) < 0
            || asid_activate(&g_spaces[0], cpu) != NEVA_STATUS_OK
            || check_word(TEST_VA, cpu, round, first) < 0) return -1;
        ((volatile uint64_t*)TEST_VA)[cpu] = pattern(round, first, cpu);
        if (rendezvous(cpu, &stage) < 0) return -1;
        if (cpu == mutator) {
            // Refuse tag retirement while any CPU can still refill this owner.
            if (asid_retire(&g_spaces[0]) != NEVA_STATUS_BUSY) return -1;
            // Break-before-make: unpublish, complete remote invalidation, replace.
            publish_leaf(0, 0, 0, 0);
            if (asid_invalidate_page(&g_spaces[0], TEST_VA) != NEVA_STATUS_OK) return -1;
            publish_leaf(0, 0, g_pages[2], TEST_FLAGS);
            __asm__ volatile("dsb ishst\nisb" ::: "memory");
        }
        if (rendezvous(cpu, &stage) < 0 || check_word(TEST_VA, cpu, round, 2) < 0) return -1;
        ((volatile uint64_t*)TEST_VA)[cpu] = pattern(round, 2, cpu);
        if (rendezvous(cpu, &stage) < 0) return -1;
        if (cpu == mutator) {
            publish_leaf(0, 0, 0, 0);
            if (asid_invalidate_space(&g_spaces[0]) != NEVA_STATUS_OK) return -1;
            publish_leaf(0, 0, g_pages[2], TEST_FLAGS | PTE_RO);
            __asm__ volatile("dsb ishst\nisb" ::: "memory");
        }
        // A cached writable translation must not survive the remote downgrade.
        if (rendezvous(cpu, &stage) < 0 || probe(TEST_VA, 1) < 0
            || check_word(TEST_VA, cpu, round, 2) < 0) return -1;
        if (rendezvous(cpu, &stage) < 0) return -1;
        if (cpu == mutator) {
            publish_leaf(0, 0, 0, 0);
            if (asid_invalidate_page(&g_spaces[0], TEST_VA) != NEVA_STATUS_OK) return -1;
        }
        if (rendezvous(cpu, &stage) < 0 || probe(TEST_VA, 0) < 0) return -1;
        // B's mapping must remain independently usable after revoking A's VA.
        if (asid_activate(&g_spaces[1], cpu) != NEVA_STATUS_OK
            || check_word(TEST_VA, cpu, round, second) < 0) return -1;
        if (asid_activate(&g_spaces[cpu & 1U], cpu) != NEVA_STATUS_OK
            || check_word(GLOBAL_VA, cpu, round, 3) < 0) return -1;
        if (rendezvous(cpu, &stage) < 0) return -1;
        if (cpu == mutator) {
            publish_leaf(0, 1, 0, 0);
            publish_leaf(1, 1, 0, 0);
            address_space_arch_invalidate_global_page(GLOBAL_VA);
            publish_leaf(0, 1, g_pages[4], TEST_FLAGS & ~PTE_NG);
            publish_leaf(1, 1, g_pages[4], TEST_FLAGS & ~PTE_NG);
            __asm__ volatile("dsb ishst\nisb" ::: "memory");
        }
        if (rendezvous(cpu, &stage) < 0 || check_word(GLOBAL_VA, cpu, round, 4) < 0) return -1;
        if (rendezvous(cpu, &stage) < 0) return -1;
        if (cpu == mutator) {
            publish_leaf(0, 1, 0, 0);
            publish_leaf(1, 1, 0, 0);
            address_space_arch_invalidate_all();
            publish_leaf(0, 0, g_pages[first], TEST_FLAGS);
            __asm__ volatile("dsb ishst\nisb" ::: "memory");
        }
        if (rendezvous(cpu, &stage) < 0 || probe(GLOBAL_VA, 0) < 0) return -1;
        // Refill both tags after the broad flush so retirement must invalidate
        // live translations before a later owner can reuse each tag.
        if (asid_activate(&g_spaces[0], cpu) != NEVA_STATUS_OK
            || check_word(TEST_VA, cpu, round, first) < 0
            || asid_activate(&g_spaces[1], cpu) != NEVA_STATUS_OK
            || check_word(TEST_VA, cpu, round, second) < 0
            || asid_activate(&g_kernel, cpu) != NEVA_STATUS_OK) return -1;
        if (rendezvous(cpu, &stage) < 0) return -1;
        if (cpu == 0) {
            if (asid_retire(&g_spaces[0]) != NEVA_STATUS_OK
                || asid_retire(&g_spaces[1]) != NEVA_STATUS_OK) return -1;
        }
        if (rendezvous(cpu, &stage) < 0) return -1;
    }
    // Isolate retirement from the broad TLBI checks above. During this phase
    // ASID retirement is the ONLY invalidation: no all/page flush may hide a
    // stale tag. The odd 255-tag pool switches every reused tag to the other
    // immutable root/physical page after wraparound.
    if (cpu == 0) {
        for (uint32_t page = 0; page < 2; page++) {
            for (uint32_t word = 0; word < PAGE_SIZE / 8; word++)
                ((uint64_t*)g_pages[page])[word] = pattern(TEST_ROUNDS, page, word);
            publish_leaf(page, 0, g_pages[page], TEST_FLAGS);
        }
        __asm__ volatile("dsb ishst\nisb" ::: "memory");
    }
    if (rendezvous(cpu, &stage) < 0) return -1;
    for (uint32_t round = 0; round < ASID_USER_LIMIT * 2U; round++) {
        uint32_t page = round & 1U;
        if (cpu == 0) {
            g_spaces[0].pgd = (uint64_t*)g_tables[page][0];
            g_spaces[0].pgd_physical = g_tables[page][0];
            if (asid_allocate(&g_spaces[0]) != NEVA_STATUS_OK) return -1;
            uint16_t tag = (uint16_t)g_spaces[0].asid;
            if (g_retire_seen[tag]) g_retire_reused++;
            g_retire_seen[tag] = 1;
        }
        if (rendezvous(cpu, &stage) < 0
            || asid_activate(&g_spaces[0], cpu) != NEVA_STATUS_OK
            || check_word(TEST_VA, cpu, TEST_ROUNDS, page) < 0
            || asid_activate(&g_kernel, cpu) != NEVA_STATUS_OK
            || rendezvous(cpu, &stage) < 0) return -1;
        if (cpu == 0 && asid_retire(&g_spaces[0]) != NEVA_STATUS_OK) return -1;
        if (rendezvous(cpu, &stage) < 0) return -1;
    }
    return 0;
}

int boot_vm_run(uint32_t cpu, BootVmFaultProbe probe) {
    if (cpu >= g_cpus || !probe) return -1;
    int result = run_cpu(cpu, probe);
    if (result < 0) __atomic_store_n(&g_failed, 1U, __ATOMIC_RELEASE);
    return result;
}

int boot_vm_finish(void) {
    if (__atomic_load_n(&g_failed, __ATOMIC_ACQUIRE) || g_reused != ASID_USER_LIMIT
        || g_retire_reused != ASID_USER_LIMIT
        || g_spaces[0].asid || g_spaces[1].asid) return -1;
    // All workers have returned to the borrowed bootstrap root and both ASIDs
    // have been retired. Only these private tables/data pages may be released.
    for (uint32_t space = 0; space < 2; space++) {
        for (uint32_t level = 0; level < 4; level++) {
            if (pmm_frame_release(g_tables[space][level]) < 0) return -1;
        }
        g_spaces[space].pgd = NULL;
        g_spaces[space].pgd_physical = 0;
    }
    for (uint32_t i = 0; i < 5; i++) {
        if (pmm_frame_release(g_pages[i]) < 0) return -1;
    }
    return pmm_free_count() == g_free_before && pmm_check_invariants() == 0 ? 0 : -1;
}

uint32_t boot_vm_rounds(void) { return TEST_ROUNDS; }

uint32_t boot_vm_reused_tags(void) { return g_reused; }

uint32_t boot_vm_retire_reused_tags(void) { return g_retire_reused; }
