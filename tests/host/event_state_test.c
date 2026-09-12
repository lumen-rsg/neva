#include "event.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>

#define WORKERS 4
#define TOKENS_PER_WORKER 25000

static NevaEvent g_event;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static atomic_uint g_consumed;

static int expect(int condition, const char* name) {
    if (condition) return 0;
    printf("FAIL: %s\n", name);
    return 1;
}

static void* producer(void* opaque) {
    (void)opaque;
    for (int i = 0; i < TOKENS_PER_WORKER; i++) {
        uint64_t wake_count = 0;
        pthread_mutex_lock(&g_lock);
        NevaStatus status = event_state_prepare_signal(&g_event, 1, &wake_count);
        pthread_mutex_unlock(&g_lock);
        if (status != NEVA_STATUS_OK || wake_count != 0) return (void*)1;
    }
    return NULL;
}

static void* consumer(void* opaque) {
    (void)opaque;
    int local = 0;
    while (local < TOKENS_PER_WORKER) {
        pthread_mutex_lock(&g_lock);
        NevaStatus status = event_state_consume(&g_event);
        pthread_mutex_unlock(&g_lock);
        if (status == NEVA_STATUS_OK) {
            local++;
            atomic_fetch_add_explicit(&g_consumed, 1, memory_order_relaxed);
        } else if (status != NEVA_STATUS_WOULD_BLOCK) {
            return (void*)1;
        }
    }
    return NULL;
}

int main(void) {
    int failed = 0;
    NevaEvent observed = { .maximum = 1, .counter = 1 };
    for (int i = 0; i < 160; i++) {
        failed += expect(event_state_peek(&observed) == NEVA_STATUS_OK
            && observed.counter == 1 && observed.wait_head == NULL,
            "lifecycle observers cannot steal the reader's readiness");
    }
    failed += expect(event_state_consume(&observed) == NEVA_STATUS_OK
        && event_state_peek(&observed) == NEVA_STATUS_WOULD_BLOCK,
        "reader owns the token after repeated observation");
    failed += expect(event_state_mark_completed(&observed, NEVA_STATUS_PEER_RESTARTED) == NEVA_STATUS_OK
        && event_state_peek(&observed) == NEVA_STATUS_PEER_RESTARTED
        && event_state_peek(&observed) == NEVA_STATUS_PEER_RESTARTED
        && event_state_consume(&observed) == NEVA_STATUS_PEER_RESTARTED,
        "restart completion remains visible to observers and waiters");
    NevaEvent destroyed = { .maximum = 1 };
    event_state_mark_destroyed(&destroyed);
    failed += expect(event_state_peek(&destroyed) == NEVA_STATUS_PEER_CLOSED
        && event_state_peek(NULL) == NEVA_STATUS_INVALID_ARGUMENT, "peek closed/null");
    NevaThread first = { 0 };
    NevaThread second = { 0 };
    NevaThread third = { 0 };
    NevaEvent fifo = { .maximum = 1 };
    first.wait.reason = BLOCK_REASON_EVENT;
    second.wait.reason = BLOCK_REASON_EVENT;
    third.wait.reason = BLOCK_REASON_EVENT;
    event_state_enqueue(&fifo, &first);
    event_state_enqueue(&fifo, &second);
    event_state_enqueue(&fifo, &third);

    uint64_t wake_count = 0;
    failed += expect(event_state_prepare_signal(&fifo, 2, &wake_count)
                         == NEVA_STATUS_OK && wake_count == 2
                         && fifo.counter == 0,
                     "queued tokens are assigned before the counter");
    failed += expect(fifo.wait_head == &first && fifo.wait_tail == &third,
                     "FIFO endpoints");
    event_state_unlink(&fifo, &first);
    failed += expect(fifo.wait_head == &second
                         && second.wait.queue_previous == NULL,
                     "FIFO first unlink");
    event_state_unlink(&fifo, &second);
    failed += expect(fifo.wait_head == &third && fifo.wait_tail == &third,
                     "FIFO second unlink");

    NevaEvent overflow = { .maximum = 1 };
    first.wait.reason = BLOCK_REASON_EVENT;
    second.wait.reason = BLOCK_REASON_EVENT;
    event_state_enqueue(&overflow, &first);
    event_state_enqueue(&overflow, &second);
    wake_count = 99;
    failed += expect(event_state_prepare_signal(&overflow, 4, &wake_count)
                         == NEVA_STATUS_OVERFLOW
                         && wake_count == 0 && overflow.counter == 0
                         && overflow.wait_head == &first
                         && overflow.wait_tail == &second,
                     "overflow is atomic");

    g_event.maximum = UINT64_MAX;
    pthread_t producers[WORKERS];
    pthread_t consumers[WORKERS];
    for (int i = 0; i < WORKERS; i++) {
        pthread_create(&producers[i], NULL, producer, NULL);
        pthread_create(&consumers[i], NULL, consumer, NULL);
    }
    for (int i = 0; i < WORKERS; i++) {
        void* producer_result = NULL;
        void* consumer_result = NULL;
        pthread_join(producers[i], &producer_result);
        pthread_join(consumers[i], &consumer_result);
        failed += expect(producer_result == NULL && consumer_result == NULL,
                         "concurrent signal/wait result");
    }
    failed += expect(atomic_load_explicit(&g_consumed, memory_order_relaxed)
                         == WORKERS * TOKENS_PER_WORKER
                         && g_event.counter == 0,
                     "concurrent tokens are neither lost nor duplicated");

    event_state_mark_destroyed(&g_event);
    failed += expect(event_state_consume(&g_event) == NEVA_STATUS_PEER_CLOSED,
                     "destroyed consume");
    failed += expect(event_state_prepare_signal(&g_event, 1, &wake_count)
                         == NEVA_STATUS_PEER_CLOSED,
                     "destroyed signal");

    NevaEvent completed = { .maximum = 1 };
    failed += expect(event_state_mark_completed(
                         &completed, NEVA_STATUS_IO) == NEVA_STATUS_OK
                     && event_state_consume(&completed) == NEVA_STATUS_IO
                     && event_state_mark_completed(
                            &completed, NEVA_STATUS_OK) == NEVA_STATUS_STALE
                     && event_state_prepare_signal(
                            &completed, 1, &wake_count)
                            == NEVA_STATUS_PEER_CLOSED,
                     "terminal completion retains its exact result");

    NevaEvent busy = { .maximum = 1 };
    failed += expect(event_state_mark_completed(
                         &busy, NEVA_STATUS_BUSY) == NEVA_STATUS_OK
                     && event_state_consume(&busy) == NEVA_STATUS_BUSY,
                     "terminal completion retains invalidate busy");

    if (failed) return 1;
    puts("event_state_test: PASS");
    return 0;
}
