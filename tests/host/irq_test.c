#include "irq.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#define THREAD_COUNT 8
#define DISPATCH_COUNT 10000

typedef struct {
    uint32_t intid;
    atomic_int calls;
    int register_result;
} ThreadCase;

static void fail(const char* message) {
    fprintf(stderr, "irq_test: %s\n", message);
    exit(1);
}

static void counting_handler(uint32_t intid, void* ctx) {
    ThreadCase* test = (ThreadCase*)ctx;
    if (!test || test->intid != intid) fail("handler context mismatch");
    atomic_fetch_add_explicit(&test->calls, 1, memory_order_relaxed);
}

static void conflicting_handler(uint32_t intid, void* ctx) {
    (void)intid;
    (void)ctx;
}

static void* register_and_dispatch(void* arg) {
    ThreadCase* test = (ThreadCase*)arg;
    test->register_result = irq_register(test->intid, counting_handler, test);
    for (int i = 0; i < DISPATCH_COUNT; i++) irq_dispatch(test->intid);
    return NULL;
}

int main(void) {
    irq_init();

    ThreadCase primary = { .intid = 30, .calls = 0, .register_result = -1 };
    ThreadCase secondary = { .intid = 30, .calls = 0, .register_result = -1 };
    if (irq_register(30, counting_handler, &primary) != 0) {
        fail("initial PPI registration failed");
    }
    if (irq_register(30, counting_handler, &secondary) != 0) {
        fail("idempotent PPI registration failed");
    }
    if (irq_register(30, conflicting_handler, NULL) == 0) {
        fail("conflicting PPI handler was accepted");
    }
    irq_dispatch(30);
    if (atomic_load(&primary.calls) != 1 || atomic_load(&secondary.calls) != 0) {
        fail("PPI registration did not preserve the first context");
    }

    ThreadCase spi = { .intid = 48, .calls = 0, .register_result = -1 };
    if (irq_register(spi.intid, counting_handler, &spi) != 0) {
        fail("SPI registration failed");
    }
    if (irq_register(spi.intid, counting_handler, &spi) == 0) {
        fail("duplicate SPI registration was accepted");
    }

    pthread_t threads[THREAD_COUNT];
    ThreadCase cases[THREAD_COUNT];
    for (int i = 0; i < THREAD_COUNT; i++) {
        cases[i].intid = 64U + (uint32_t)i;
        atomic_init(&cases[i].calls, 0);
        cases[i].register_result = -1;
        if (pthread_create(&threads[i], NULL, register_and_dispatch, &cases[i]) != 0) {
            fail("pthread_create failed");
        }
    }
    for (int i = 0; i < THREAD_COUNT; i++) {
        if (pthread_join(threads[i], NULL) != 0) fail("pthread_join failed");
        if (cases[i].register_result != 0) fail("concurrent registration failed");
        if (atomic_load(&cases[i].calls) != DISPATCH_COUNT) {
            fail("concurrent dispatch lost callbacks");
        }
        if (!irq_has_handler(cases[i].intid)) fail("registered handler not visible");
    }

    if (irq_has_handler(1023)) fail("unknown handler reported present");
    puts("irq_test: PASS");
    return 0;
}
