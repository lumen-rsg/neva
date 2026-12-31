#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <pthread.h>

#include "debug.h"
#include "pmm.h"
#include "physical_access.h"

#define ARENA_PAGES 2048
#define RESERVED_PAGES 16
#define STRESS_SLOTS 128
#define STRESS_ITERATIONS 10000
#define STRESS_THREADS 4
#define THREAD_STRESS_SLOTS 32
#define THREAD_STRESS_ITERATIONS 5000

typedef struct {
    uintptr_t paddr;
    int order;
} Allocation;

static _Alignas(PAGE_SIZE << BUDDY_MAX_ORDER) uint8_t g_arena[ARENA_PAGES * PAGE_SIZE];

IConsole* g_console = NULL;

void kmsg_write(int level, const char* msg) {
    (void)level;
    (void)msg;
}

static int fail(const char* reason) {
    printf("pmm_test: FAIL: %s\n", reason);
    return 1;
}

static uint32_t random_next(uint32_t* state) {
    *state = *state * 1664525U + 1013904223U;
    return *state;
}

typedef struct {
    uint32_t random_state;
    int failed;
} ThreadStress;

static void* stress_thread(void* opaque) {
    ThreadStress* stress = (ThreadStress*)opaque;
    Allocation slots[THREAD_STRESS_SLOTS] = { 0 };
    for (int iteration = 0; iteration < THREAD_STRESS_ITERATIONS; iteration++) {
        size_t slot = random_next(&stress->random_state) % THREAD_STRESS_SLOTS;
        if (slots[slot].paddr == 0) {
            int order = (int)(random_next(&stress->random_state) % 5);
            uintptr_t paddr = pmm_alloc_pages(order);
            if (paddr != 0) {
                size_t alignment = ((size_t)1 << order) * PAGE_SIZE;
                if ((paddr & (alignment - 1)) != 0) {
                    stress->failed = 1;
                    break;
                }
                slots[slot] = (Allocation){ .paddr = paddr, .order = order };
            }
        } else {
            pmm_free_pages(slots[slot].paddr, slots[slot].order);
            slots[slot].paddr = 0;
        }
    }

    for (int i = 0; i < THREAD_STRESS_SLOTS; i++) {
        if (slots[i].paddr != 0) {
            pmm_free_pages(slots[i].paddr, slots[i].order);
        }
    }
    return NULL;
}

static int run_tests(int sparse, int non_identity) {
    uintptr_t base = non_identity ? 0x20000000UL : (uintptr_t)g_arena;
    physical_access_init((uintptr_t)g_arena - base);
    if (sparse) {
        BootMemoryMap map = {.banks = {{base, 512 * PAGE_SIZE},
            {base + 1024 * PAGE_SIZE, 600 * PAGE_SIZE}}, .bank_count = 2,
            .reserved = {{base, RESERVED_PAGES * PAGE_SIZE},
                         {base + 250 * PAGE_SIZE + 13, PAGE_SIZE}}, .reserved_count = 2};
        size_t needed = pmm_metadata_size(&map);
        if (!needed || pmm_init_map(&map, base + RESERVED_PAGES * PAGE_SIZE, needed) < 0)
            return fail("sparse bank initialization");
        if (pmm_frame_acquire(base + 700 * PAGE_SIZE) == 0
            || pmm_frame_release(base + 250 * PAGE_SIZE) == 0
            || pmm_frame_release(base + 251 * PAGE_SIZE) == 0)
            return fail("hole or partial reservation admitted");
        if (pmm_alloc_pages(10)) return fail("block crossed bank or reservation");
    } else pmm_init(base, sizeof(g_arena), base + RESERVED_PAGES * PAGE_SIZE);
    size_t initial_free = pmm_free_count();
    if (initial_free == 0 || pmm_total_count() != (sparse ? 1112 : ARENA_PAGES)
        || pmm_check_invariants() < 0) {
        return fail("initial invariants");
    }

    uintptr_t block = pmm_alloc_pages(3);
    if (block == 0 || (block & ((8 * PAGE_SIZE) - 1)) != 0
        || pmm_free_count() != initial_free - 8
        || pmm_check_invariants() < 0) {
        return fail("order-3 allocation");
    }

    size_t rejected_before = pmm_rejected_free_count();
    pmm_free_page(block);
    pmm_free_pages(block, 2);
    pmm_free_pages(block + PAGE_SIZE, 3);
    pmm_free_pages(block + 1, 3);
    pmm_free_pages(base - PAGE_SIZE, 0);
    pmm_free_pages(base + sizeof(g_arena), 0);
    pmm_free_pages(block, -1);
    pmm_free_pages(block, BUDDY_MAX_ORDER + 1);
    if (pmm_free_count() != initial_free - 8
        || pmm_rejected_free_count() != rejected_before + 8
        || pmm_check_invariants() < 0) {
        return fail("invalid free rejection");
    }

    pmm_free_pages(block, 3);
    if (pmm_free_count() != initial_free || pmm_check_invariants() < 0) {
        return fail("valid block free");
    }
    pmm_free_pages(block, 3);
    if (pmm_free_count() != initial_free
        || pmm_rejected_free_count() != rejected_before + 9
        || pmm_check_invariants() < 0) {
        return fail("double-free rejection");
    }

    uintptr_t referenced = pmm_alloc_page();
    if (referenced == 0 || pmm_frame_refcount(referenced) != 1
        || pmm_frame_kind(referenced) != PMM_FRAME_PRIVATE
        || pmm_frame_set_kind(referenced, PMM_FRAME_SHM) < 0
        || pmm_frame_acquire(referenced) < 0
        || pmm_frame_pin(referenced) < 0
        || pmm_frame_refcount(referenced) != 2
        || pmm_frame_pincount(referenced) != 1
        || pmm_frame_kind(referenced) != PMM_FRAME_SHM) {
        return fail("frame ownership setup");
    }
    pmm_free_page(referenced);
    pmm_free_page(referenced);
    if (pmm_frame_refcount(referenced) != 0
        || pmm_frame_pincount(referenced) != 1
        || pmm_free_count() != initial_free - 1) {
        return fail("pin defers final release");
    }
    if (pmm_frame_unpin(referenced) < 0
        || pmm_free_count() != initial_free
        || pmm_frame_kind(referenced) != PMM_FRAME_FREE
        || pmm_check_invariants() < 0) {
        return fail("unpin releases frame exactly once");
    }

    Allocation slots[STRESS_SLOTS] = { 0 };
    uint32_t random_state = 0x4E455641U;
    for (int iteration = 0; iteration < STRESS_ITERATIONS; iteration++) {
        size_t slot = random_next(&random_state) % STRESS_SLOTS;
        if (slots[slot].paddr == 0) {
            int order = (int)(random_next(&random_state) % 6);
            uintptr_t paddr = pmm_alloc_pages(order);
            if (paddr != 0) {
                size_t alignment = ((size_t)1 << order) * PAGE_SIZE;
                if ((paddr & (alignment - 1)) != 0) {
                    return fail("randomized allocation alignment");
                }
                slots[slot].paddr = paddr;
                slots[slot].order = order;
            }
        } else {
            pmm_free_pages(slots[slot].paddr, slots[slot].order);
            slots[slot].paddr = 0;
        }
        if ((iteration & 31) == 0 && pmm_check_invariants() < 0) {
            return fail("randomized stress invariant");
        }
    }

    for (int i = 0; i < STRESS_SLOTS; i++) {
        if (slots[i].paddr != 0) {
            pmm_free_pages(slots[i].paddr, slots[i].order);
        }
    }
    if (pmm_free_count() != initial_free || pmm_check_invariants() < 0) {
        return fail("randomized stress cleanup");
    }

    if (pmm_commit_pool_init(128) < 0
        || pmm_system_reserve_count() != 128
        || pmm_commit_reserve(256) < 0
        || pmm_commit_reserved_count() != 256) {
        return fail("commit pool initialization");
    }
    uintptr_t user_pages[ARENA_PAGES];
    size_t user_page_count = 0;
    while (user_page_count < ARENA_PAGES) {
        uintptr_t page = pmm_alloc_user_page();
        if (page == 0) break;
        user_pages[user_page_count++] = page;
    }
    if (pmm_free_count() != 384
        || user_page_count != initial_free - 384
        || pmm_alloc_user_page() != 0) {
        return fail("ordinary user reserve enforcement");
    }
    uintptr_t committed = pmm_alloc_committed_page();
    if (committed == 0 || pmm_free_count() != 383
        || pmm_commit_reserved_count() != 256) {
        return fail("committed candidate allocation");
    }
    pmm_commit_materialize(1);
    pmm_commit_restore(1);
    if (pmm_commit_reserved_count() != 256) {
        return fail("commit materialize and restore");
    }
    pmm_free_page(committed);
    pmm_commit_release(256);
    for (size_t i = 0; i < user_page_count; i++) {
        pmm_free_page(user_pages[i]);
    }
    if (pmm_free_count() != initial_free
        || pmm_commit_reserved_count() != 0
        || pmm_check_invariants() < 0) {
        return fail("commit pool cleanup");
    }

    size_t cow_free = pmm_free_count();
    uintptr_t cow_source = pmm_alloc_page();
    if (cow_source == 0 || pmm_commit_reserve(1) < 0
        || pmm_frame_share(cow_source, 1) < 0
        || pmm_frame_refcount(cow_source) != 2
        || pmm_commit_reserved_count() != 1
        || pmm_cow_claim(cow_source) != 0
        || pmm_cow_claim(cow_source) != 1
        || pmm_frame_refcount(cow_source) != 3) {
        return fail("COW frame claim");
    }
    uintptr_t cow_replacement = pmm_alloc_committed_page();
    if (cow_replacement == 0
        || pmm_frame_mapping_release(cow_source) < 0) {
        return fail("COW replacement allocation");
    }
    pmm_cow_claim_commit(cow_source);
    if (pmm_frame_refcount(cow_source) != 1
        || pmm_commit_reserved_count() != 0
        || pmm_frame_mapping_release(cow_source) < 0
        || pmm_frame_mapping_release(cow_replacement) < 0
        || pmm_free_count() != cow_free || pmm_check_invariants() < 0) {
        return fail("COW claim commit");
    }

    // Three mappings need two successive COW copies. Completing the first
    // must not consume the second mapping's frame-owned reservation.
    cow_source = pmm_alloc_page();
    if (!cow_source || pmm_commit_reserve(2) < 0
        || pmm_frame_share(cow_source, 1) < 0
        || pmm_frame_share(cow_source, 1) < 0) return fail("COW three-way setup");
    for (unsigned copy = 0; copy < 2; copy++) {
        if (pmm_cow_claim(cow_source) != 0) return fail("COW three-way claim");
        cow_replacement = pmm_alloc_committed_page();
        if (!cow_replacement || pmm_frame_mapping_release(cow_source) < 0) {
            return fail("COW three-way replacement");
        }
        pmm_cow_claim_commit(cow_source);
        if (pmm_frame_mapping_release(cow_replacement) < 0) return fail("COW replacement cleanup");
    }
    if (pmm_frame_mapping_release(cow_source) < 0
        || pmm_commit_reserved_count() != 0 || pmm_free_count() != cow_free
        || pmm_check_invariants() < 0) return fail("COW three-way cleanup");

    // A fork can roll back its added mapping while a different mapper owns a
    // COW claim. Both completing and aborting that claim must release all credit.
    for (unsigned abort_copy = 0; abort_copy < 2; abort_copy++) {
        cow_source = pmm_alloc_page();
        if (!cow_source || pmm_commit_reserve(1) < 0
            || pmm_frame_share(cow_source, 1) < 0 || pmm_cow_claim(cow_source) != 0
            || pmm_commit_reserve(1) < 0 || pmm_frame_share(cow_source, 1) < 0) {
            return fail("COW fork rollback setup");
        }
        pmm_frame_share_rollback(cow_source, 1);
        pmm_commit_release(1); // Rolled-back child's restored VMA reservation.
        if (abort_copy) {
            pmm_cow_claim_abort(cow_source);
            if (pmm_commit_reserved_count() != 1
                || pmm_frame_mapping_release(cow_source) < 0) return fail("COW rollback abort");
        } else {
            cow_replacement = pmm_alloc_committed_page();
            if (!cow_replacement || pmm_frame_mapping_release(cow_source) < 0) {
                return fail("COW rollback replacement");
            }
            pmm_cow_claim_commit(cow_source);
            if (pmm_frame_mapping_release(cow_replacement) < 0) return fail("COW rollback copy cleanup");
        }
        if (pmm_frame_mapping_release(cow_source) < 0
            || pmm_commit_reserved_count() != 0 || pmm_free_count() != cow_free
            || pmm_check_invariants() < 0) return fail("COW fork rollback cleanup");
    }

    // An unrelated mapper can die while a copy is claimed. Aborting afterward
    // must return only the credit still needed, not over-reserve the frame.
    cow_source = pmm_alloc_page();
    if (!cow_source || pmm_commit_reserve(2) < 0
        || pmm_frame_share(cow_source, 1) < 0
        || pmm_frame_share(cow_source, 1) < 0
        || pmm_cow_claim(cow_source) != 0
        || pmm_frame_mapping_release(cow_source) < 0) return fail("COW concurrent death setup");
    pmm_cow_claim_abort(cow_source);
    if (pmm_commit_reserved_count() != 1 || pmm_cow_claim(cow_source) != 0) {
        return fail("COW abort after mapper death");
    }
    pmm_cow_claim_abort(cow_source);
    if (pmm_frame_mapping_release(cow_source) < 0
        || pmm_frame_mapping_release(cow_source) < 0
        || pmm_commit_reserved_count() != 0 || pmm_free_count() != cow_free
        || pmm_check_invariants() < 0) return fail("COW concurrent death cleanup");

    cow_source = pmm_alloc_page();
    if (cow_source == 0 || pmm_commit_reserve(1) < 0
        || pmm_frame_share(cow_source, 1) < 0
        || pmm_cow_claim(cow_source) != 0) {
        return fail("COW abort setup");
    }
    pmm_cow_claim_abort(cow_source);
    if (pmm_frame_refcount(cow_source) != 2
        || pmm_commit_reserved_count() != 1
        || pmm_frame_mapping_release(cow_source) < 0
        || pmm_commit_reserved_count() != 0
        || pmm_frame_mapping_release(cow_source) < 0
        || pmm_free_count() != cow_free || pmm_check_invariants() < 0) {
        return fail("COW claim abort");
    }

    pmm_enable_smp();
    pthread_t threads[STRESS_THREADS];
    ThreadStress thread_stress[STRESS_THREADS];
    for (int i = 0; i < STRESS_THREADS; i++) {
        thread_stress[i] = (ThreadStress){
            .random_state = 0xA110C000U + (uint32_t)i,
            .failed = 0,
        };
        if (pthread_create(&threads[i], NULL, stress_thread,
                           &thread_stress[i]) != 0) {
            return fail("concurrent stress start");
        }
    }
    for (int i = 0; i < STRESS_THREADS; i++) {
        if (pthread_join(threads[i], NULL) != 0 || thread_stress[i].failed) {
            return fail("concurrent stress worker");
        }
    }
    if (pmm_free_count() != initial_free || pmm_check_invariants() < 0) {
        return fail("concurrent stress cleanup");
    }

    uintptr_t pages[ARENA_PAGES];
    size_t page_count = 0;
    while (page_count < ARENA_PAGES) {
        uintptr_t paddr = pmm_alloc_page();
        if (paddr == 0) break;
        if (sparse && ((paddr >= base + 512 * PAGE_SIZE && paddr < base + 1024 * PAGE_SIZE)
            || paddr >= base + 1624 * PAGE_SIZE || paddr == base + 250 * PAGE_SIZE
            || paddr == base + 251 * PAGE_SIZE)) return fail("allocated a hole/reservation");
        pages[page_count++] = paddr;
    }
    if (page_count != initial_free || pmm_free_count() != 0
        || pmm_alloc_page() != 0 || pmm_check_invariants() < 0) {
        return fail("single-page exhaustion");
    }
    for (size_t i = 0; i < page_count; i++) pmm_free_page(pages[i]);
    if (pmm_free_count() != initial_free || pmm_check_invariants() < 0) {
        return fail("single-page coalescing");
    }

    puts("pmm_test: PASS");
    return 0;
}

int main(void) {
    if (run_tests(0, 0) || run_tests(1, 0)
        || run_tests(0, 1) || run_tests(1, 1)) return 1;
    physical_access_init(0);
    uintptr_t base = (uintptr_t)g_arena;
    // These two banks are adjacent buddy halves in packed metadata, but are
    // physically separated. Metadata lives in a third bank. Never merge them.
    BootMemoryMap split = {.banks = {{base, 128 * PAGE_SIZE},
        {base + 1152 * PAGE_SIZE, 128 * PAGE_SIZE},
        {base + 1536 * PAGE_SIZE, 128 * PAGE_SIZE}}, .bank_count = 3};
    size_t storage = pmm_metadata_size(&split);
    if (pmm_init_map(&split, base + 1536 * PAGE_SIZE, storage) < 0
        || pmm_check_invariants() < 0 || pmm_alloc_pages(8)) return fail("packed bank boundary");
    uintptr_t held[384];
    size_t count = 0, expected = pmm_free_count();
    while (count < 384 && (held[count] = pmm_alloc_page()) != 0) count++;
    if (count != expected || pmm_check_invariants() < 0) return fail("packed bank exhaustion");
    for (size_t i = 0; i < count; i++) pmm_free_page(held[i]);
    if (pmm_free_count() != expected || pmm_check_invariants() < 0 || pmm_alloc_pages(8))
        return fail("packed bank coalescing");

    // Verify per-CPU order-0 page magazine (PCP) under SMP mode: refill, fast
    // pop/push, overflow batch drain, commit-pool drain, and full coalescing.
    BootMemoryMap pcp_map = {.banks = {{base, sizeof(g_arena)}}, .bank_count = 1};
    size_t pcp_meta = pmm_metadata_size(&pcp_map);
    if (pmm_init_map(&pcp_map, base, pcp_meta) < 0) return fail("pcp init");
    size_t pcp_initial = pmm_free_count();
    if (pmm_commit_pool_init(16) < 0) return fail("pcp commit pool init");
    pmm_enable_smp();
    uintptr_t pcp_pages[96];
    for (size_t i = 0; i < 96; i++) {
        pcp_pages[i] = pmm_alloc_user_page();
        if (!pcp_pages[i]) return fail("pcp alloc");
    }
    if (pmm_free_count() != pcp_initial - 96) return fail("pcp free count after alloc");
    for (size_t i = 0; i < 96; i++) pmm_free_page(pcp_pages[i]);
    if (pmm_free_count() != pcp_initial) return fail("pcp free count after free");
    if (pmm_commit_reserve(pcp_initial - 16) < 0) return fail("pcp drain on commit reserve");
    pmm_commit_release(pcp_initial - 16);

    // Regression: PCP magazines must never allow pmm_alloc_user_page() to
    // steal system_reserve_pages or committed_pages.
    // Case A: kernel alloc+free while at reserve boundary must not cache in PCP.
    uintptr_t user_drain[ARENA_PAGES];
    size_t user_drained = 0;
    while (user_drained < ARENA_PAGES) {
        uintptr_t p = pmm_alloc_user_page();
        if (!p) break;
        user_drain[user_drained++] = p;
    }
    if (user_drained != pcp_initial - 16 || pmm_free_count() != 16
        || pmm_alloc_user_page() != 0) {
        return fail("pcp reserve drain setup");
    }
    uintptr_t kern_res = pmm_alloc_page();
    if (!kern_res) return fail("pcp kernel reserve alloc");
    pmm_free_page(kern_res);
    if (pmm_free_count() != 16 || pmm_alloc_user_page() != 0) {
        return fail("pcp user stole reserve via free");
    }

    // Case B: kernel alloc dipping below reserve drains existing PCP magazine
    // (using order-1 pmm_alloc_pages(1) to enter buddy_alloc_locked while PCP
    // is non-empty).
    pmm_free_page(user_drain[--user_drained]);
    pmm_free_page(user_drain[--user_drained]);
    uintptr_t kblock = pmm_alloc_pages(1);
    if (!kblock || pmm_free_count() != 16 || pmm_alloc_user_page() != 0) {
        return fail("pcp user stole reserve after kernel order-1 dip");
    }
    uintptr_t kdip = pmm_alloc_page();
    if (!kdip || pmm_free_count() != 15 || pmm_alloc_user_page() != 0) {
        return fail("pcp user stole reserve after kernel order-0 dip");
    }
    pmm_free_page(kdip);
    pmm_free_pages(kblock, 1);
    if (pmm_free_count() != 18) return fail("pcp case B restore");
    user_drain[user_drained++] = pmm_alloc_user_page();
    user_drain[user_drained++] = pmm_alloc_user_page();
    if (!user_drain[user_drained - 1] || !user_drain[user_drained - 2]
        || pmm_free_count() != 16 || pmm_alloc_user_page() != 0) {
        return fail("pcp case B re-drain");
    }

    // Case C: pmm_commit_restore() pushing floor above free_pages drains PCP.
    pmm_free_page(user_drain[--user_drained]);
    pmm_free_page(user_drain[--user_drained]);
    pmm_commit_restore(4);
    if (pmm_alloc_user_page() != 0) {
        return fail("pcp user stole commit after commit_restore");
    }
    pmm_commit_release(4);

    for (size_t i = 0; i < user_drained; i++) pmm_free_page(user_drain[i]);
    if (pmm_free_count() != pcp_initial || pmm_check_invariants() < 0) {
        return fail("pcp invariants");
    }

    BootMemoryMap map = {.banks = {{base, sizeof(g_arena)}}, .bank_count = 1};
    size_t bytes = pmm_metadata_size(&map);
    if (pmm_init_map(&map, base, bytes - 1) == 0 || pmm_alloc_page()) return fail("short metadata");
    map.reserved[0] = (BootRamRange){base, PAGE_SIZE}; map.reserved_count = 1;
    if (pmm_init_map(&map, base, bytes) == 0 || pmm_alloc_page()) return fail("reserved metadata");
    map.bank_count = 2; map.banks[1] = map.banks[0];
    if (pmm_metadata_size(&map)) return fail("overlapping banks");
    map.bank_count = 1; map.banks[0] = (BootRamRange){UINTPTR_MAX - PAGE_SIZE + 1, PAGE_SIZE};
    if (pmm_metadata_size(&map)) return fail("overflowing bank");
#if UINTPTR_MAX > 0xFFFFFFFFUL
    // Reject maps whose packed slot count exceeds the 24-bit free-list index limit.
    map.bank_count = 1;
    map.reserved_count = 0;
    map.banks[0] = (BootRamRange){0x40000000UL, (size_t)0xFFFFFFUL * PAGE_SIZE};
    if (pmm_metadata_size(&map)) return fail("24-bit slot cap not enforced");
#endif

    // Verify metadata-only free lists never touch free physical RAM during init,
    // split, or merge, and that unsorted/overlapping/adjacent/sub-page/cross-bank
    // reservations produce exact free/reserved partitioning.
    for (size_t i = 0; i < sizeof(g_arena); i++) g_arena[i] = 0xA5U;
    BootMemoryMap complex = {
        .banks = {
            {base, 512 * PAGE_SIZE},
            {base + 1024 * PAGE_SIZE, 512 * PAGE_SIZE},
        },
        .bank_count = 2,
        .reserved = {
            // Unsorted, overlapping, adjacent, sub-page, and cross-bank ranges.
            {base + 1200 * PAGE_SIZE + 7, PAGE_SIZE},         // bank 1: pages 176..177
            {base + 400 * PAGE_SIZE, 200 * PAGE_SIZE},        // spans bank 0 tail into hole
            {base + 300 * PAGE_SIZE, 16 * PAGE_SIZE},         // bank 0: pages 300..315
            {base + 310 * PAGE_SIZE, 16 * PAGE_SIZE},         // overlaps -> 300..325
            {base + 326 * PAGE_SIZE, 4 * PAGE_SIZE},          // adjacent -> 300..329
            {base + 900 * PAGE_SIZE, 150 * PAGE_SIZE},        // hole into bank 1 head (0..25)
            {base + 10 * PAGE_SIZE, 4 * PAGE_SIZE},           // bank 0: pages 10..13
        },
        .reserved_count = 7,
    };
    size_t complex_meta_bytes = pmm_metadata_size(&complex);
    size_t complex_meta_pages = complex_meta_bytes / PAGE_SIZE;
    uintptr_t complex_meta = base + 20 * PAGE_SIZE;
    if (!complex_meta_bytes
        || pmm_init_map(&complex, complex_meta, complex_meta_bytes) < 0
        || pmm_check_invariants() < 0) {
        return fail("complex reservation init");
    }
    // Expected reserved in bank 0: [10..14)=4, metadata=complex_meta_pages,
    // [300..330)=30, [400..512)=112 -> 146 + complex_meta_pages.
    // Expected reserved in bank 1: [0..26)=26, [176..178)=2 -> 28.
    size_t expected_complex_free = (512U - 146U - complex_meta_pages) + (512U - 28U);
    if (pmm_free_count() != expected_complex_free) {
        return fail("complex reservation free count");
    }
    // Ensure not a single byte outside the metadata region was touched by init.
    for (size_t i = 0; i < sizeof(g_arena); i++) {
        uintptr_t addr = base + i;
        if (addr >= complex_meta && addr < complex_meta + complex_meta_bytes) continue;
        if (g_arena[i] != 0xA5U) return fail("pmm init touched free physical RAM");
    }
    // Exercise split + merge across orders without writing to allocated pages,
    // then re-verify free RAM remains completely untouched.
    uintptr_t a8 = pmm_alloc_pages(8);
    uintptr_t a4 = pmm_alloc_pages(4);
    uintptr_t a0 = pmm_alloc_page();
    if (!a8 || !a4 || !a0 || pmm_check_invariants() < 0) {
        return fail("complex reservation alloc");
    }
    pmm_free_page(a0);
    pmm_free_pages(a4, 4);
    pmm_free_pages(a8, 8);
    if (pmm_free_count() != expected_complex_free || pmm_check_invariants() < 0) {
        return fail("complex reservation free");
    }
    for (size_t i = 0; i < sizeof(g_arena); i++) {
        uintptr_t addr = base + i;
        if (addr >= complex_meta && addr < complex_meta + complex_meta_bytes) continue;
        if (g_arena[i] != 0xA5U) return fail("pmm split/merge touched free physical RAM");
    }

    // All-reserved bank (only metadata + reserved ranges, zero free pages).
    BootMemoryMap full_res = {
        .banks = {{base, 128 * PAGE_SIZE}},
        .bank_count = 1,
        .reserved = {{base + 4 * PAGE_SIZE, 124 * PAGE_SIZE}},
        .reserved_count = 1,
    };
    size_t full_meta = pmm_metadata_size(&full_res);
    if (!full_meta || full_meta > 4 * PAGE_SIZE
        || pmm_init_map(&full_res, base, 4 * PAGE_SIZE) < 0
        || pmm_free_count() != 0 || pmm_alloc_page() != 0
        || pmm_check_invariants() < 0) {
        return fail("fully reserved bank");
    }

    puts("pmm_test: PASS (legacy and sparse banks, ownership/COW, pthread stress, invalid setup, zero-RAM-touch)");
    return 0;
}
