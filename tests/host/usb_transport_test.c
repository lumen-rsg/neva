#include "../../core/usb_transport.h"
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>
#include <stdio.h>
#include <sched.h>

typedef struct {
    atomic_int starts, executes, stops, entered, release;
    int block_start, block_execute, block_stop, bad_result, idle, pending;
    NevaStatus start_status, execute_status, stop_status;
    UsbTransportRequest observed;
} Fake;

static void block(Fake* f) {
    atomic_store(&f->entered, 1);
    while (!atomic_load(&f->release)) sched_yield();
}

static NevaStatus start(void* context) {
    Fake* f = context;
    atomic_fetch_add(&f->starts, 1);
    if (f->block_start) block(f);
    return f->start_status;
}

static NevaStatus run(void* context, const UsbTransportRequest* request, UsbTransportResult* result) {
    Fake* f = context;
    atomic_fetch_add(&f->executes, 1);
    if (f->block_execute) block(f);
    f->observed = *request;
    *result = (UsbTransportResult){.actual_length = f->bad_result ? 513U : request->length,
                                   .speed = request->operation == USB_TRANSPORT_ATTACH ? 1U : 0U};
    if (request->operation == USB_TRANSPORT_INTERRUPT_POLL) {
        f->pending = f->idle;
        if (f->idle) result->actual_length = 0;
    }
    memset(result->data, 0xc5, sizeof(result->data));
    return f->execute_status;
}

static NevaStatus stop(void* context) {
    Fake* f = context;
    atomic_fetch_add(&f->stops, 1);
    if (f->block_stop) block(f);
    if (f->stop_status == NEVA_STATUS_OK) f->pending = 0;
    return f->stop_status;
}

static const UsbTransportBackend backend = {.start = start, .execute = run, .stop = stop};

typedef struct {
    UsbTransport* t;
    uint64_t generation;
    UsbTransportRequest request;
    UsbTransportResult result;
    NevaStatus status;
    int opening, retiring;
} Worker;

static void* work(void* arg) {
    Worker* w = arg;
    if (w->opening) w->status = usb_transport_open(w->t, 17, &w->generation);
    else if (w->retiring) w->status = usb_transport_retire(w->t, 17, w->generation);
    else w->status = usb_transport_execute(w->t, 17, w->generation, &w->request, &w->result);
    return NULL;
}

static uint64_t open_attached(UsbTransport* t) {
    uint64_t generation;
    UsbTransportResult result;
    UsbTransportRequest attach = {.operation = USB_TRANSPORT_ATTACH, .root_port = 1};
    assert(usb_transport_open(t, 17, &generation) == NEVA_STATUS_OK);
    assert(usb_transport_execute(t, 17, generation, &attach, &result) == NEVA_STATUS_OK);
    return generation;
}

static void test_admission(void) {
    Fake f = {0};
    UsbTransport t;
    usb_transport_init(&t, &backend, &f);
    uint64_t generation = 0, unused = 99;
    UsbTransportResult result;
    UsbTransportRequest request = {.operation = USB_TRANSPORT_NOOP};
    assert(usb_transport_open(&t, 0, &generation) == NEVA_STATUS_INVALID_ARGUMENT);
    assert(usb_transport_open(&t, 17, &generation) == NEVA_STATUS_OK);
    assert(usb_transport_open(&t, 18, &unused) == NEVA_STATUS_BUSY && unused == 99);
    assert(usb_transport_execute(&t, 18, generation, &request, &result) == NEVA_STATUS_ACCESS_DENIED);
    assert(usb_transport_execute(&t, 17, generation + 1, &request, &result) == NEVA_STATUS_STALE);
    assert(usb_transport_retire(&t, 18, generation) == NEVA_STATUS_ACCESS_DENIED);
    assert(usb_transport_retire(&t, 17, generation) == NEVA_STATUS_OK);
    assert(usb_transport_execute(&t, 17, generation, &request, &result) == NEVA_STATUS_STALE);
    uint64_t newer = open_attached(&t);
    assert(newer > generation);
    assert(usb_transport_execute(&t, 17, generation, &request, &result) == NEVA_STATUS_STALE);
    assert(usb_transport_retire(&t, 17, generation) == NEVA_STATUS_STALE);
    assert(usb_transport_retire(&t, 17, newer) == NEVA_STATUS_OK);
    t.generation = UINT64_MAX;
    assert(usb_transport_open(&t, 17, &unused) == NEVA_STATUS_LIMIT_REACHED && unused == 99);
    assert(atomic_load(&f.starts) == 2 && atomic_load(&f.stops) == 2);
}

static void test_requests(void) {
    Fake f = {0};
    UsbTransport t;
    usb_transport_init(&t, &backend, &f);
    uint64_t generation = open_attached(&t);
    UsbTransportResult result, before;
    memset(&result, 0xa5, sizeof(result));
    before = result;
    UsbTransportRequest bad[] = {
        {.operation = UINT32_MAX},
        {.operation = USB_TRANSPORT_NOOP, .reserved = 1},
        {.operation = USB_TRANSPORT_NOOP, .length = 1},
        {.operation = USB_TRANSPORT_ATTACH, .root_port = 2},
        {.operation = USB_TRANSPORT_EP0_PACKET, .packet_size = 9},
        {.operation = USB_TRANSPORT_CONTROL, .length = 513},
        {.operation = USB_TRANSPORT_CONTROL, .root_port = 1},
        {.operation = USB_TRANSPORT_CONTROL, .request_type = 0x60},
        {.operation = USB_TRANSPORT_CONTROL, .request_type = 0, .request = 5},
        {.operation = USB_TRANSPORT_CONTROL, .request_type = 0x80, .data = {1}},
        {.operation = USB_TRANSPORT_CONTROL, .length = 0, .data = {1}},
    };
    int calls = atomic_load(&f.executes);
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        assert(usb_transport_execute(&t, 17, generation, &bad[i], &result) == NEVA_STATUS_INVALID_ARGUMENT);
        assert(!memcmp(&result, &before, sizeof(result)));
    }
    assert(atomic_load(&f.executes) == calls);
    UsbTransportRequest input = {.operation = USB_TRANSPORT_CONTROL, .request_type = 0x80, .length = 18};
    assert(usb_transport_execute(&t, 17, generation, &input, &result) == NEVA_STATUS_OK);
    for (size_t i = 0; i < sizeof(result.data); i++) assert(result.data[i] == (i < 18 ? 0xc5 : 0));
    UsbTransportRequest output = {.operation = USB_TRANSPORT_CONTROL, .length = 1, .data = {0x5a}};
    assert(usb_transport_execute(&t, 17, generation, &output, &result) == NEVA_STATUS_OK);
    assert(f.observed.data[0] == 0x5a);
    for (size_t i = 0; i < sizeof(result.data); i++) assert(!result.data[i]);
    f.bad_result = 1;
    before = result;
    assert(usb_transport_execute(&t, 17, generation, &input, &result) == NEVA_STATUS_IO);
    assert(!memcmp(&result, &before, sizeof(result)) && atomic_load(&f.stops) == 1);
}

static void test_revoke_inflight(int opening) {
    Fake f = {0};
    UsbTransport t;
    usb_transport_init(&t, &backend, &f);
    Worker w = {.t = &t, .opening = opening,
        .request = {.operation = USB_TRANSPORT_CONTROL, .request_type = 0x80, .length = 18}};
    if (opening) f.block_start = 1;
    else { w.generation = open_attached(&t); f.block_execute = 1; }
    memset(&w.result, 0xa5, sizeof(w.result));
    UsbTransportResult before = w.result;
    pthread_t thread;
    assert(!pthread_create(&thread, NULL, work, &w));
    while (!atomic_load(&f.entered)) sched_yield();
    UsbTransportInfo info;
    usb_transport_query(&t, &info);
    assert(info.state == (opening ? USB_TRANSPORT_STARTING : USB_TRANSPORT_EXECUTING));
    assert(usb_transport_retire(&t, 17, info.generation) == NEVA_STATUS_WOULD_BLOCK);
    usb_transport_query(&t, &info);
    assert(info.cancellation_pending);
    assert(atomic_load(&f.stops) == 0);
    UsbTransportRequest noop = {.operation = USB_TRANSPORT_NOOP};
    UsbTransportResult ignored;
    assert(usb_transport_execute(&t, 17, info.generation, &noop, &ignored) == NEVA_STATUS_BUSY);
    if (!opening) w.request.length = 511; // Backend must receive the prior snapshot.
    atomic_store(&f.release, 1);
    assert(!pthread_join(thread, NULL));
    assert(w.status == NEVA_STATUS_CANCELLED && atomic_load(&f.stops) == 1);
    assert(!memcmp(&before, &w.result, sizeof(before)));
    if (opening) assert(w.generation == 0);
    else assert(f.observed.length == 18);
    usb_transport_query(&t, &info);
    assert(info.state == USB_TRANSPORT_IDLE && !info.cancellation_pending);
}

static void test_stop_quarantine(void) {
    Fake f = {0};
    UsbTransport t;
    usb_transport_init(&t, &backend, &f);
    Worker w = {.t = &t, .retiring = 1, .generation = open_attached(&t)};
    f.block_stop = 1;
    f.stop_status = NEVA_STATUS_TIMED_OUT;
    pthread_t thread;
    assert(!pthread_create(&thread, NULL, work, &w));
    while (!atomic_load(&f.entered)) sched_yield();
    uint64_t ignored;
    assert(usb_transport_open(&t, 18, &ignored) == NEVA_STATUS_BUSY);
    assert(usb_transport_retire(&t, 17, w.generation) == NEVA_STATUS_WOULD_BLOCK);
    atomic_store(&f.release, 1);
    assert(!pthread_join(thread, NULL));
    assert(w.status == NEVA_STATUS_IO && atomic_load(&f.stops) == 1);
    UsbTransportInfo info;
    usb_transport_query(&t, &info);
    assert(info.state == USB_TRANSPORT_QUARANTINED);
    assert(usb_transport_open(&t, 17, &ignored) == NEVA_STATUS_IO);
    assert(usb_transport_retire(&t, 17, w.generation) == NEVA_STATUS_IO);
    assert(atomic_load(&f.stops) == 1);
    // A failed partial start must also fence DMA and can quarantine.
    Fake failed = {.start_status = NEVA_STATUS_IO, .stop_status = NEVA_STATUS_IO};
    UsbTransport other;
    usb_transport_init(&other, &backend, &failed);
    assert(usb_transport_open(&other, 17, &ignored) == NEVA_STATUS_IO);
    usb_transport_query(&other, &info);
    assert(info.state == USB_TRANSPORT_QUARANTINED && atomic_load(&failed.stops) == 1);
}

static void test_interrupt(void) {
    Fake f = {0}; UsbTransport t;
    usb_transport_init(&t, &backend, &f);
    uint64_t generation = open_attached(&t);
    UsbTransportResult result;
    UsbTransportRequest config = {.operation = USB_TRANSPORT_INTERRUPT_CONFIGURE,
        .index = 0x81, .packet_size = 8, .value = 10};
    UsbTransportRequest poll = {.operation = USB_TRANSPORT_INTERRUPT_POLL, .length = 8};
    assert(usb_transport_execute(&t, 17, generation, &poll, &result) == NEVA_STATUS_BAD_STATE);
    UsbTransportRequest bad = config; bad.index = 1;
    assert(usb_transport_execute(&t, 17, generation, &bad, &result) == NEVA_STATUS_INVALID_ARGUMENT);
    bad = config; bad.packet_size = 65;
    assert(usb_transport_execute(&t, 17, generation, &bad, &result) == NEVA_STATUS_INVALID_ARGUMENT);
    bad = config; bad.value = 0;
    assert(usb_transport_execute(&t, 17, generation, &bad, &result) == NEVA_STATUS_INVALID_ARGUMENT);
    assert(usb_transport_execute(&t, 17, generation, &config, &result) == NEVA_STATUS_OK);
    assert(usb_transport_execute(&t, 17, generation, &config, &result) == NEVA_STATUS_BAD_STATE);
    UsbTransportRequest control = {.operation = USB_TRANSPORT_CONTROL};
    assert(usb_transport_execute(&t, 17, generation, &control, &result) == NEVA_STATUS_BAD_STATE);
    bad = poll; bad.length = 64;
    assert(usb_transport_execute(&t, 17, generation, &bad, &result) == NEVA_STATUS_BAD_STATE);
    f.idle = 1;
    for (unsigned i = 0; i < 1000; i++) {
        assert(usb_transport_execute(&t, 17, generation, &poll, &result) == NEVA_STATUS_OK);
        assert(!result.actual_length && f.pending && !atomic_load(&f.stops));
        for (size_t j = 0; j < sizeof(result.data); j++) assert(!result.data[j]);
    }
    f.idle = 0;
    assert(usb_transport_execute(&t, 17, generation, &poll, &result) == NEVA_STATUS_OK);
    assert(result.actual_length == 8 && result.data[0] == 0xc5 && !result.data[8]);
    f.idle = 1;
    assert(usb_transport_execute(&t, 17, generation, &poll, &result) == NEVA_STATUS_OK && f.pending);
    f.block_stop = 1;
    Worker w = {.t = &t, .retiring = 1, .generation = generation};
    pthread_t thread; assert(!pthread_create(&thread, NULL, work, &w));
    while (!atomic_load(&f.entered)) sched_yield();
    uint64_t ignored;
    assert(usb_transport_open(&t, 18, &ignored) == NEVA_STATUS_BUSY && f.pending);
    atomic_store(&f.release, 1); assert(!pthread_join(thread, NULL));
    assert(w.status == NEVA_STATUS_OK && !f.pending);
    assert(usb_transport_open(&t, 18, &ignored) == NEVA_STATUS_OK);
    assert(!t.interrupt_packet);
    assert(usb_transport_retire(&t, 18, ignored) == NEVA_STATUS_OK);
}

int main(void) {
    test_interrupt();
    test_admission();
    test_requests();
    test_revoke_inflight(0);
    test_revoke_inflight(1);
    test_stop_quarantine();
    puts("USB transport admission, snapshots, revoke races, generations and quarantine: PASS");
}
