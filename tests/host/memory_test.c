#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "debug.h"
#include "memory.h"
#include "pmm.h"
#include "thread.h"

#define TEST_HEADER_SIZE 32
#define STRESS_SLOTS 64
#define STRESS_ITERATIONS 20000
#define STRESS_THREADS 4
#define THREAD_SLOTS 24
#define THREAD_ITERATIONS 5000

typedef struct {
    void* ptr;
    size_t size;
} Allocation;

typedef struct {
    uint32_t random_state;
    int failed;
} ThreadStress;

static int g_pmm_calls;
static int g_lowest_pmm_order;

IConsole* g_console = NULL;

void kmsg_write(int level, const char* msg) {
    (void)level;
    (void)msg;
}

uintptr_t pmm_alloc_pages(int order) {
    g_pmm_calls++;
    if (order < g_lowest_pmm_order) g_lowest_pmm_order = order;
    return 0;
}

static int fail(const char* reason) {
    printf("memory_test: FAIL: %s\n", reason);
    return 1;
}

static uint32_t random_next(uint32_t* state) {
    *state = *state * 1664525U + 1013904223U;
    return *state;
}

static void* stress_thread(void* opaque) {
    ThreadStress* stress = (ThreadStress*)opaque;
    Allocation slots[THREAD_SLOTS] = { 0 };

    for (int iteration = 0; iteration < THREAD_ITERATIONS; iteration++) {
        size_t slot = random_next(&stress->random_state) % THREAD_SLOTS;
        if (!slots[slot].ptr) {
            size_t size = random_next(&stress->random_state) % 512 + 1;
            uint8_t* ptr = (uint8_t*)kmalloc(size);
            if (ptr) {
                if (((uintptr_t)ptr & 15U) != 0) {
                    stress->failed = 1;
                    break;
                }
                for (size_t i = 0; i < size; i++) {
                    if (ptr[i] != 0) {
                        stress->failed = 1;
                        break;
                    }
                    ptr[i] = (uint8_t)(slot + 1);
                }
                if (stress->failed) break;
                slots[slot] = (Allocation){ .ptr = ptr, .size = size };
            }
        } else {
            kfree(slots[slot].ptr);
            slots[slot] = (Allocation){ 0 };
        }
    }

    for (int i = 0; i < THREAD_SLOTS; i++) {
        if (slots[i].ptr) kfree(slots[i].ptr);
    }
    return NULL;
}

int main(void) {
    kmalloc_early_init();
    if (kmalloc_get_used() != 0 || kmalloc_get_size() != 128 * 1024
        || kmalloc_check_invariants() < 0) {
        return fail("initial heap state");
    }

    uint8_t* first = (uint8_t*)kmalloc(96);
    uint8_t* second = (uint8_t*)kmalloc(64);
    if (!first || !second || ((uintptr_t)first & 15U) != 0
        || ((uintptr_t)second & 15U) != 0) {
        return fail("aligned allocation");
    }
    for (size_t i = 0; i < 96; i++) first[i] = 0xA5;

    uint8_t outside = 0;
    size_t rejected = kmalloc_rejected_free_count();
    kfree(first + 16);
    kfree(first + 1);
    kfree(&outside);
    if (kmalloc_rejected_free_count() != rejected + 3
        || kmalloc_check_invariants() < 0) {
        return fail("interior or foreign free rejection");
    }
    for (size_t i = 0; i < 96; i++) {
        if (first[i] != 0xA5) return fail("rejected free changed allocation");
    }

    kfree(first);
    kfree(first);
    if (kmalloc_rejected_free_count() != rejected + 4
        || kmalloc_check_invariants() < 0) {
        return fail("duplicate free rejection");
    }
    kfree(second);

    kmalloc_early_init();
    first = (uint8_t*)kmalloc(64);
    second = (uint8_t*)kmalloc(64);
    if (!first || !second) return fail("metadata test allocation");
    uint32_t* first_header_size = (uint32_t*)(first - TEST_HEADER_SIZE);
    uint32_t saved_size = *first_header_size;
    *first_header_size = 0;
    rejected = kmalloc_rejected_free_count();
    if (kmalloc_check_invariants() == 0) return fail("malformed size detection");
    kfree(second);
    if (kmalloc_rejected_free_count() != rejected + 1) {
        return fail("malformed walk rejection");
    }
    *first_header_size = saved_size;
    if (kmalloc_check_invariants() < 0) return fail("metadata repair");
    kfree(first);
    kfree(second);

    kmalloc_early_init();
    uint8_t* a = (uint8_t*)kmalloc(64);
    uint8_t* b = (uint8_t*)kmalloc(64);
    uint8_t* c = (uint8_t*)kmalloc(64);
    if (!a || !b || !c) return fail("coalescing allocation");
    kfree(a);
    kfree(c);
    kfree(b);
    if (kmalloc_check_invariants() < 0 || kmalloc(200) != a) {
        return fail("bidirectional coalescing");
    }

    kmalloc_early_init();
    g_pmm_calls = 0;
    g_lowest_pmm_order = BUDDY_MAX_ORDER;
    if (kmalloc(SIZE_MAX) != NULL || g_pmm_calls != 0) {
        return fail("allocation arithmetic overflow");
    }
    if (kmalloc(200 * 1024) != NULL || g_pmm_calls != 2
        || g_lowest_pmm_order != 6 || kmalloc_check_invariants() < 0) {
        return fail("bounded heap growth fallback");
    }

    kmalloc_early_init();
    NevaThread* owner = (NevaThread*)kmalloc(sizeof(NevaThread));
    NevaThread* other_owner = (NevaThread*)kmalloc(sizeof(NevaThread));
    void* owned_a = kmalloc(64);
    void* owned_b = kmalloc(64);
    if (!owner || !other_owner || !owned_a || !owned_b) {
        return fail("ownership allocation");
    }
    kmalloc_track(owner, owner);
    kmalloc_track(other_owner, other_owner);
    kmalloc_track(owned_a, owner);
    kmalloc_track(owned_b, owner);
    kmalloc_track(owned_a, owner);
    kmalloc_track(owned_a, other_owner);
    if (kmalloc_check_invariants() < 0) return fail("ownership tracking");

    rejected = kmalloc_rejected_free_count();
    kfree(owner);
    if (kmalloc_rejected_free_count() != rejected + 1
        || kmalloc_check_invariants() < 0) {
        return fail("live owner free rejection");
    }

    kfree(owned_b);
    void* replacement = kmalloc(64);
    if (replacement != owned_b || kmalloc_check_invariants() < 0) {
        return fail("owned allocation unlink");
    }

    kfree_thread_owned(other_owner);
    rejected = kmalloc_rejected_free_count();
    kfree(owned_a);
    if (kmalloc_rejected_free_count() != rejected
        || kmalloc_check_invariants() < 0) {
        return fail("cross-owner tracking rejection");
    }
    kfree_thread_owned(owner);
    rejected = kmalloc_rejected_free_count();
    kfree(replacement);
    if (kmalloc_rejected_free_count() != rejected
        || kmalloc_check_invariants() < 0) {
        return fail("unlinked allocation reuse");
    }

    kmalloc_early_init();
    owner = (NevaThread*)kmalloc(sizeof(NevaThread));
    if (!owner) return fail("large ownership list owner");
    kmalloc_track(owner, owner);
    void* owned[256];
    for (int i = 0; i < 256; i++) {
        owned[i] = kmalloc(32);
        if (!owned[i]) return fail("large ownership list allocation");
        kmalloc_track(owned[i], owner);
    }
    if (kmalloc_check_invariants() < 0) return fail("large ownership list invariant");

    kfree_thread_owned(owner);
    if (kmalloc_check_invariants() < 0) return fail("large ownership list cleanup");
    rejected = kmalloc_rejected_free_count();
    for (int i = 0; i < 256; i++) kfree(owned[i]);
    kfree(owner);
    if (kmalloc_rejected_free_count() != rejected + 257) {
        return fail("large ownership list completeness");
    }

    kmalloc_early_init();
    Allocation slots[STRESS_SLOTS] = { 0 };
    uint32_t random_state = 0x48454150U;
    for (int iteration = 0; iteration < STRESS_ITERATIONS; iteration++) {
        size_t slot = random_next(&random_state) % STRESS_SLOTS;
        if (!slots[slot].ptr) {
            size_t size = random_next(&random_state) % 1024 + 1;
            uint8_t* ptr = (uint8_t*)kmalloc(size);
            if (ptr) {
                if (((uintptr_t)ptr & 15U) != 0) {
                    return fail("randomized allocation alignment");
                }
                for (size_t i = 0; i < size; i++) {
                    if (ptr[i] != 0) return fail("randomized allocation zeroing");
                    ptr[i] = (uint8_t)(slot + 1);
                }
                slots[slot] = (Allocation){ .ptr = ptr, .size = size };
            }
        } else {
            kfree(slots[slot].ptr);
            slots[slot] = (Allocation){ 0 };
        }
        if ((iteration & 31) == 0 && kmalloc_check_invariants() < 0) {
            return fail("randomized stress invariant");
        }
    }
    for (int i = 0; i < STRESS_SLOTS; i++) {
        if (slots[i].ptr) kfree(slots[i].ptr);
    }
    if (kmalloc_check_invariants() < 0) return fail("randomized stress cleanup");

    pthread_t threads[STRESS_THREADS];
    ThreadStress thread_stress[STRESS_THREADS];
    for (int i = 0; i < STRESS_THREADS; i++) {
        thread_stress[i] = (ThreadStress){
            .random_state = 0xC0FFEE00U + (uint32_t)i,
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
    if (kmalloc_check_invariants() < 0) return fail("concurrent stress cleanup");

    puts("memory_test: PASS");
    return 0;
}
