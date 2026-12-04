#include "usb_service.h"
#include "usb_abi.h"
#include "device_abi.h"
#include "handle.h"
#include "thread.h"
#include "event.h"
#include "user_access.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <pthread.h>
#include <stdatomic.h>
#include <sched.h>

static int fail_alloc, allocations;
void* kmalloc(size_t size) {
    if (fail_alloc && --fail_alloc == 0) return NULL;
    void* p = calloc(1, size);
    if (p) allocations++;
    return p;
}
void kfree(void* p) { if (p) allocations--; free(p); }
void event_capability_removed(NevaEvent* e, uint32_t pid) { (void)e; (void)pid; }
int copy_from_rpc(const NevaMessage* m, void* dst, uintptr_t src, size_t bytes) {
    (void)m;
    if (src < 4096) return -1;
    memcpy(dst, (void*)src, bytes);
    return 0;
}
int copy_to_rpc(const NevaMessage* m, uintptr_t dst, const void* src, size_t bytes) {
    (void)m;
    if (dst < 4096) return -1;
    memcpy((void*)dst, src, bytes);
    return 0;
}

static atomic_int pause_stage, entered, resume_worker;
static unsigned starts, executes, stops;
static int fail_start, fail_execute, fail_stop, pending_dma;
static void pause_at(int stage) {
    if (atomic_load(&pause_stage) != stage) return;
    atomic_store(&entered, 1);
    while (!atomic_load(&resume_worker)) sched_yield();
}
static NevaStatus start(void* context) {
    (void)context; starts++; pause_at(1);
    return fail_start ? NEVA_STATUS_IO : NEVA_STATUS_OK;
}
static NevaStatus execute(void* context, const UsbTransportRequest* r, UsbTransportResult* out) {
    (void)context; executes++; pause_at(2);
    if (r->operation == USB_TRANSPORT_INTERRUPT_POLL) pending_dma = 1;
    *out = (UsbTransportResult){.speed = r->operation == USB_TRANSPORT_ATTACH ? 1 : 0};
    return fail_execute ? NEVA_STATUS_IO : NEVA_STATUS_OK;
}
static NevaStatus stop(void* context) {
    (void)context; stops++; pause_at(3);
    if (!fail_stop) pending_dma = 0;
    return fail_stop ? NEVA_STATUS_IO : NEVA_STATUS_OK;
}
static const UsbTransportBackend backend = {.start = start, .execute = execute, .stop = stop};
static NevaThread owner, other;
static NevaObject process, other_process, domain;
static NevaDeviceResourceOpenV1 open_request = {
    .magic = NEVA_DEVICE_RESOURCE_OPEN_MAGIC, .version = NEVA_DEVICE_ABI_VERSION,
    .size = sizeof(open_request), .expected_reset_generation = 1,
    .requested_rights = HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_ADMIN,
};
static int64_t open_lease(void) {
    NevaMessage m = {.caller = &owner, .arg0 = (uintptr_t)&open_request, .arg1 = sizeof(open_request)};
    return (int64_t)usb_service_open(&m);
}
static int64_t rpc(NevaThread* caller, uint32_t handle, uint32_t method, void* data, size_t bytes) {
    NevaObject* object = process_handle_acquire_rpc(caller, handle, method, NULL);
    if (!object) return NEVA_STATUS_ACCESS_DENIED;
    NevaMessage m = {.caller = caller, .method = method, .arg0 = (uintptr_t)data, .arg1 = bytes};
    int64_t result = (int64_t)object->vtable->rpc(object, &m);
    object_release(object);
    return result;
}
static NevaUsbResultV1 query(uint32_t handle) {
    NevaUsbResultV1 result;
    assert(rpc(&owner, handle, USB_HOST_RPC_QUERY, &result, sizeof(result)) == 0);
    return result;
}
static void submit(uint32_t handle, uint64_t sequence) {
    NevaUsbRequestV1 r = {.magic = NEVA_USB_REQUEST_MAGIC, .version = NEVA_USB_ABI_VERSION,
                         .size = sizeof(r), .sequence = sequence, .operation = NEVA_USB_NOOP};
    assert(rpc(&owner, handle, USB_HOST_RPC_SUBMIT, &r, sizeof(r)) == 0);
}
static void* pump(void* ignored) { (void)ignored; usb_service_pump(); return NULL; }
static pthread_t paused_pump(int stage) {
    atomic_store(&pause_stage, stage); atomic_store(&entered, 0); atomic_store(&resume_worker, 0);
    pthread_t t; assert(!pthread_create(&t, NULL, pump, NULL));
    while (!atomic_load(&entered)) sched_yield();
    return t;
}
static void finish(pthread_t thread) {
    atomic_store(&resume_worker, 1); assert(!pthread_join(thread, NULL)); atomic_store(&pause_stage, 0);
}
static void close_lease(uint32_t h) { assert(process_handle_release(&owner, h) == 0); }

int main(void) {
    object_init(&process, NULL); object_init(&other_process, NULL); object_init(&domain, NULL);
    object_acquire(&process); object_acquire(&other_process); object_acquire(&domain);
    owner.service_process = (void*)&process; owner.service_domain = (void*)&domain;
    other.service_process = (void*)&other_process; other.service_domain = (void*)&domain;
    assert(handle_table_init(&owner) == 0 && handle_table_init(&other) == 0);
    int baseline = allocations;
    UsbTransport transport;
    usb_transport_init(&transport, &backend, NULL);
    usb_service_init(&transport);
    fail_alloc = 1; assert(open_lease() == NEVA_STATUS_NO_MEMORY);
    fail_alloc = 2; assert(open_lease() == NEVA_STATUS_NO_MEMORY);
    usb_service_pump(); assert(usb_service_idle()); assert(starts == 0);
    assert(allocations == baseline);
    open_request.requested_rights |= HANDLE_RIGHT_TRANSFER;
    assert(open_lease() == NEVA_STATUS_INVALID_ARGUMENT);
    open_request.requested_rights &= ~HANDLE_RIGHT_TRANSFER;
    uint32_t h = (uint32_t)open_lease(); assert(h && (int32_t)h > 0);
    assert(query(h).state == NEVA_USB_OPENING); assert(open_lease() == NEVA_STATUS_BUSY);
    // Owner death during start cannot free the queue or reopen before stop.
    pthread_t thread = paused_pump(1);
    usb_service_domain_stopped(&domain); assert(open_lease() == NEVA_STATUS_BUSY);
    close_lease(h); finish(thread); assert(usb_service_idle()); assert(stops == 1);
    assert(allocations == baseline && domain.ref_count == 1 && process.ref_count == 1);
    h = (uint32_t)open_lease(); usb_service_pump();
    assert(query(h).state == NEVA_USB_READY);
    NevaUsbRequestV1 bad = {.magic = NEVA_USB_REQUEST_MAGIC, .version = 9, .size = sizeof(bad)};
    assert(rpc(&owner,h,USB_HOST_RPC_SUBMIT,&bad,sizeof(bad)) == NEVA_STATUS_INVALID_ARGUMENT);
    assert(rpc(&owner,h,USB_HOST_RPC_SUBMIT,(void*)1,sizeof(bad)) == NEVA_STATUS_FAULT);
    assert(rpc(&owner,h,USB_HOST_RPC_QUERY,(void*)1,sizeof(NevaUsbResultV1)) == NEVA_STATUS_FAULT);
    assert(query(h).sequence == 0 && executes == 0);
    // A cloned handle is pinned and typed, but another Process cannot use it.
    assert(process_handle_clone_all(&other, &owner) == 0);
    NevaUsbResultV1 output;
    assert(rpc(&other,h,USB_HOST_RPC_QUERY,&output,sizeof(output)) == NEVA_STATUS_ACCESS_DENIED);
    process_handle_release_all(&other);
    assert(handle_table_init(&other) == 0);
    uint32_t read = process_handle_copy(&owner, h, HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT);
    assert(read && query(read).state == NEVA_USB_READY);
    assert(rpc(&owner,read,USB_HOST_RPC_SUBMIT,NULL,0) == NEVA_STATUS_ACCESS_DENIED);
    assert(rpc(&owner,read,USB_HOST_RPC_RETIRE,NULL,0) == NEVA_STATUS_ACCESS_DENIED);
    close_lease(read);
    assert(!process_handle_transfer(&owner, &other, h, HANDLE_RIGHT_RPC));
    submit(h,1); assert(query(h).state == NEVA_USB_QUEUED);
    bad = (NevaUsbRequestV1){.magic = NEVA_USB_REQUEST_MAGIC, .version = 1, .size = sizeof(bad),
                             .operation = NEVA_USB_NOOP, .sequence = 2};
    assert(rpc(&owner,h,USB_HOST_RPC_SUBMIT,&bad,sizeof(bad)) == NEVA_STATUS_BUSY);
    thread = paused_pump(2);
    usb_service_domain_stopped(&domain);
    assert(query(h).status == NEVA_STATUS_CANCELLED);
    assert(open_lease() == NEVA_STATUS_BUSY);
    finish(thread); assert(query(h).state == NEVA_USB_RETIRED && usb_service_idle());
    uint32_t old = h; h = (uint32_t)open_lease();
    assert(rpc(&owner,old,USB_HOST_RPC_QUERY,&output,sizeof(output)) == NEVA_STATUS_STALE);
    close_lease(old); usb_service_pump(); assert(query(h).state == NEVA_USB_READY);
    // Cancellation before dispatch does not touch hardware; close during halt
    // cannot release the domain before the private worker's halt fence.
    unsigned previous = executes;
    submit(h,1); assert(rpc(&owner,h,USB_HOST_RPC_RETIRE,NULL,0) == 0);
    thread = paused_pump(3); close_lease(h); assert(open_lease() == NEVA_STATUS_BUSY);
    finish(thread); assert(executes == previous && usb_service_idle());
    h = (uint32_t)open_lease(); usb_service_pump();
    submit(h,1); usb_service_pump(); assert(query(h).state == NEVA_USB_DONE);
    bad.sequence = 1;
    assert(rpc(&owner,h,USB_HOST_RPC_SUBMIT,&bad,sizeof(bad)) == NEVA_STATUS_STALE);
    // Snapshot input before caller mutation; a second submit cannot overwrite.
    bad.sequence = 2;
    assert(rpc(&owner,h,USB_HOST_RPC_SUBMIT,&bad,sizeof(bad)) == 0);
    bad.operation = 999; usb_service_pump(); assert(query(h).status == 0);
    fail_execute = 1; submit(h,3); usb_service_pump();
    assert(query(h).state == NEVA_USB_RETIRED && query(h).status == NEVA_STATUS_IO);
    close_lease(h); fail_execute = 0;
    // Last handle close during a backend call frees the lease object now;
    // the worker owns only static snapshots and a retained domain.
    h = (uint32_t)open_lease(); usb_service_pump(); submit(h,1);
    thread = paused_pump(2); close_lease(h);
    assert(open_lease() == NEVA_STATUS_BUSY);
    finish(thread); assert(usb_service_idle() && allocations == baseline);
    // An idle completion does not return DMA ownership. Closing the last lease
    // must still stop the backend before a replacement or domain release.
    h = (uint32_t)open_lease(); usb_service_pump();
    NevaUsbRequestV1 interrupt[] = {
        {.operation = NEVA_USB_ATTACH, .root_port = 1},
        {.operation = NEVA_USB_INTERRUPT_CONFIGURE, .index = 0x81, .packet_size = 8, .value = 10},
        {.operation = NEVA_USB_INTERRUPT_POLL, .length = 8},
    };
    for (unsigned i = 0; i < 3; i++) {
        NevaUsbRequestV1* r = &interrupt[i];
        r->magic = NEVA_USB_REQUEST_MAGIC; r->version = 1; r->size = sizeof(*r); r->sequence = i + 1;
        assert(rpc(&owner,h,USB_HOST_RPC_SUBMIT,r,sizeof(*r)) == 0);
        usb_service_pump(); assert(query(h).state == NEVA_USB_DONE && query(h).status == 0);
    }
    assert(pending_dma && !query(h).actual_length);
    close_lease(h); thread = paused_pump(3);
    assert(pending_dma && open_lease() == NEVA_STATUS_BUSY);
    finish(thread); assert(!pending_dma && usb_service_idle() && allocations == baseline);
    fail_start = 1; h = (uint32_t)open_lease(); usb_service_pump();
    assert(query(h).state == NEVA_USB_RETIRED); close_lease(h); fail_start = 0;
    h = (uint32_t)open_lease(); usb_service_pump();
    fail_stop = 1; close_lease(h); usb_service_pump();
    assert(!usb_service_idle() && open_lease() == NEVA_STATUS_IO);
    assert(allocations == baseline && process.ref_count == 1 && domain.ref_count == 1);
    process_handle_release_all(&owner); process_handle_release_all(&other);
    assert(allocations == 0);
    puts("USB service: owner identity, rights, snapshot, death/start/execute/stop, close, stale and quarantine PASS");
    return 0;
}
