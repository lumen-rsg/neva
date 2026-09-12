#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <pthread.h>

#include "debug.h"
#include "pmm.h"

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

static _Alignas(PAGE_SIZE) uint8_t g_arena[ARENA_PAGES * PAGE_SIZE];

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
    uintptr_t base = (uintptr_t)g_arena;

    for (int iteration = 0; iteration < THREAD_STRESS_ITERATIONS; iteration++) {
        size_t slot = random_next(&stress->random_state) % THREAD_STRESS_SLOTS;
        if (slots[slot].paddr == 0) {
            int order = (int)(random_next(&stress->random_state) % 5);
            uintptr_t paddr = pmm_alloc_pages(order);
            if (paddr != 0) {
                size_t alignment = ((size_t)1 << order) * PAGE_SIZE;
                if (((paddr - base) & (alignment - 1)) != 0) {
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

int main(void) {
    uintptr_t base = (uintptr_t)g_arena;
    pmm_init(base, sizeof(g_arena), base + RESERVED_PAGES * PAGE_SIZE);
    size_t initial_free = pmm_free_count();
    if (initial_free == 0 || pmm_total_count() != ARENA_PAGES
        || pmm_check_invariants() < 0) {
        return fail("initial invariants");
    }

    uintptr_t block = pmm_alloc_pages(3);
    if (block == 0 || ((block - base) & ((8 * PAGE_SIZE) - 1)) != 0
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
                if (((paddr - base) & (alignment - 1)) != 0) {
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
