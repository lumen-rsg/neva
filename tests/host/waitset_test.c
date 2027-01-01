#include "event.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Include real trap/sync.c and service cleanup/wait/recv units so waitset_test
// verifies WaitSet copy_to_user fault preservation AND deadline==0 polling.
#include "../../core/trap/sync.c"
#include "../../core/service/call/cleanup.c"
#include "../../core/service/syscall/wait.c"
#include "../../core/service/syscall/recv.c"

uint32_t g_service_payload_bytes;
SpinLock g_port_registry_lock;
NevaServicePort* g_ports[64];

static NevaThread g_cur_thread;
static AddressSpace g_cur_as;
static NevaObject* g_handle_obj;
static NevaObjectType g_handle_type;
static int g_range_accessible = 1;
static int g_copy_fail_after = -1;
static uint64_t g_uptime_ms = 500ULL;

void* physical_to_kernel(uintptr_t paddr) { return (void*)paddr; }
uint64_t scheduler_uptime_ms(void) { return g_uptime_ms; }
NevaThread* scheduler_current_thread(void) { return &g_cur_thread; }
uint64_t scheduler_switch(uint64_t current_sp) { return current_sp; }
NevaThread* scheduler_find_by_pid(uint32_t pid) { (void)pid; return NULL; }
void scheduler_thread_release(NevaThread* thread) { (void)thread; }
void scheduler_block_thread_until(NevaThread* t, BlockReason r, uint64_t d) {
    (void)t; (void)r; (void)d;
}
int scheduler_commit_current_block(NevaThread* t) { (void)t; return 0; }
int scheduler_unblock_ipc_reply(NevaThread* t, BlockReason r,
                                uint64_t x0, uint64_t x1, uint64_t x2,
                                uint8_t n) {
    (void)t; (void)r; (void)x0; (void)x1; (void)x2; (void)n;
    return 0;
}
uint64_t thread_signal_delivery_epoch(const NevaThread* t) { (void)t; return 0; }
uint64_t ipc_rendezvous_lock(void) { return 0ULL; }
void ipc_rendezvous_unlock(uint64_t flags) { (void)flags; }
void ipc_bounce_release(uintptr_t paddr) { (void)paddr; }
int ipc_window_map_receive(NevaThread* t, uintptr_t pa, size_t len) {
    (void)t; (void)pa; (void)len; return 0;
}
int ipc_window_deliver_payload(struct NevaThread* t, const void* src,
                               uint32_t len, uintptr_t* out) {
    (void)t; (void)src; (void)len;
    if (out) *out = 0;
    return 0;
}
void ipc_window_clear_active_len(NevaThread* t) { (void)t; }
void ipc_window_release_nonpersistent(NevaThread* t) { (void)t; }
void service_fail_dispatched_call(NevaServicePort* port,
                                  const ServiceCall* call, NevaStatus status) {
    (void)port; (void)call; (void)status;
}
int service_pager_fault_record_valid(const NevaPagerFaultV1* f) {
    (void)f; return 0;
}
NevaStatus byte_stream_create(NevaThread* caller, neva_handle_t* r,
                              neva_handle_t* w) {
    (void)caller; (void)r; (void)w; return NEVA_STATUS_NOT_SUPPORTED;
}
neva_handle_t process_handle_register(NevaThread* t, NevaObject* obj,
                                      uint32_t rights) {
    (void)t; (void)obj; (void)rights; return NEVA_INVALID_HANDLE;
}
neva_handle_t process_handle_register_with_flags(NevaThread* t, NevaObject* obj,
                                                 uint32_t rights,
                                                 uint32_t flags) {
    (void)t; (void)obj; (void)rights; (void)flags; return NEVA_INVALID_HANDLE;
}
int process_handle_release(NevaThread* t, neva_handle_t h) {
    (void)t; (void)h; return 0;
}
NevaObject* process_handle_acquire_typed(NevaThread* t, neva_handle_t h,
                                         uint32_t req, NevaObjectType expected,
                                         uint32_t* rights_out) {
    (void)t; (void)req; (void)rights_out;
    if (h == 1U && g_handle_obj && g_handle_type == expected) {
        return object_acquire(g_handle_obj);
    }
    return NULL;
}
int user_range_accessible(AddressSpace* as, uintptr_t va, size_t size, int w) {
    (void)as; (void)va; (void)size; (void)w;
    return g_range_accessible;
}
static void (*g_copy_fault_hook)(void);

int copy_to_user(AddressSpace* as, uintptr_t dst, const void* src, size_t n) {
    (void)as;
    if (g_copy_fail_after == 0) {
        if (g_copy_fault_hook) {
            void (*hook)(void) = g_copy_fault_hook;
            g_copy_fault_hook = NULL;
            hook();
        }
        return -1;
    }
    if (g_copy_fail_after > 0) g_copy_fail_after--;
    memcpy((void*)dst, src, n);
    return 0;
}
int copy_from_user(AddressSpace* as, void* dst, uintptr_t src, size_t n) {
    (void)as;
    memcpy(dst, (const void*)src, n);
    return 0;
}

static uint32_t g_cap_removed_pid;
static NevaEvent* g_cap_removed_event;
static uint32_t g_destroyed_events;
static uint32_t g_completed_wakeup;
static NevaStatus g_completed_status;

void* kmalloc(size_t size) { return calloc(1, size); }
void kfree(void* ptr) { free(ptr); }

NevaObject* object_acquire(NevaObject* obj) {
    if (obj) __atomic_fetch_add(&obj->ref_count, 1U, __ATOMIC_ACQ_REL);
    return obj;
}

void object_release(NevaObject* obj) {
    if (!obj) return;
    uint32_t prev = __atomic_fetch_sub(&obj->ref_count, 1U, __ATOMIC_ACQ_REL);
    assert(prev > 0U);
    if (prev == 1U && obj->vtable && obj->vtable->destroy) {
        obj->vtable->destroy(obj);
    }
}

NevaStatus scheduler_event_signal(NevaEvent* event, uint64_t count) {
    uint64_t wake = 0;
    return event_state_prepare_signal(event, count, &wake);
}

NevaStatus scheduler_event_complete(NevaEvent* event, NevaStatus status) {
    NevaStatus res = event_state_mark_completed(event, status);
    if (res == NEVA_STATUS_OK) {
        g_completed_wakeup++;
        g_completed_status = status;
    }
    return res;
}

NevaStatus scheduler_event_wait_epoch(NevaEvent* event, NevaThread* thread,
                                      uint64_t deadline_ns, uint32_t flags,
                                      uint64_t signal_epoch, TrapFrame* frame,
                                      int* blocked_out) {
    (void)thread;
    (void)deadline_ns;
    (void)signal_epoch;
    (void)frame;
    *blocked_out = 0;
    NevaStatus st = (flags & EVENT_WAIT_PEEK)
        ? event_state_peek(event) : event_state_consume(event);
    return st;
}

NevaStatus scheduler_event_wait(NevaEvent* event, NevaThread* thread,
                                uint64_t deadline_ns, uint32_t flags,
                                TrapFrame* frame, int* blocked_out) {
    return scheduler_event_wait_epoch(event, thread, deadline_ns, flags, 0,
                                      frame, blocked_out);
}

NevaStatus scheduler_event_wait_any_ex(NevaEvent* const* events, uint32_t count,
                                       NevaThread* thread, uint64_t deadline_ns,
                                       uint32_t flags, TrapFrame* frame,
                                       int* blocked_out,
                                       uint32_t* ready_index_out,
                                       uint64_t* ready_mask_out) {
    (void)thread;
    (void)deadline_ns;
    (void)frame;
    *blocked_out = 0;
    for (uint32_t i = 0; i < count; i++) {
        NevaStatus st = (flags & EVENT_WAIT_PEEK)
            ? event_state_peek(events[i]) : event_state_consume(events[i]);
        if (st != NEVA_STATUS_WOULD_BLOCK) {
            uint64_t mask = 1ULL << i;
            for (uint32_t k = i + 1U; k < count; k++) {
                if (event_state_peek(events[k]) != NEVA_STATUS_WOULD_BLOCK) {
                    mask |= (1ULL << k);
                }
            }
            if (ready_index_out) *ready_index_out = i;
            if (ready_mask_out) *ready_mask_out = mask;
            return st;
        }
    }
    return NEVA_STATUS_WOULD_BLOCK;
}

NevaStatus scheduler_event_wait_any(NevaEvent* const* events, uint32_t count,
                                    NevaThread* thread, uint64_t deadline_ns,
                                    uint32_t flags, TrapFrame* frame,
                                    int* blocked_out) {
    return scheduler_event_wait_any_ex(events, count, thread, deadline_ns,
                                       flags, frame, blocked_out, NULL, NULL);
}

void scheduler_event_destroy(NevaEvent* event) {
    event_state_mark_destroyed(event);
    g_destroyed_events++;
}

void scheduler_event_capability_removed(NevaEvent* event, uint32_t holder_pid) {
    g_cap_removed_event = event;
    g_cap_removed_pid = holder_pid;
}

static NevaWaitSet* g_aba_ws;
static NevaEvent* g_aba_ev_a;
static NevaEvent* g_aba_ev_b;

static void aba_recycle_slot_hook(void) {
    assert(waitset_del(g_aba_ws, g_aba_ev_a) == NEVA_STATUS_OK);
    assert(waitset_add(g_aba_ws, g_aba_ev_b, 0xBBBBULL, 0U) == NEVA_STATUS_OK);
}

int main(void) {
    // 1. Freeze-check Wave 2 ABI constants & layout.
    assert(SYS_MADVISE == 81);
    assert(SYS_EVENT_WAIT_ANY_EX == 82);
    assert(SYS_WAITSET_CREATE == 83);
    assert(SYS_WAITSET_CTL == 84);
    assert(SYS_WAITSET_WAIT == 85);
    assert(NEVA_OBJECT_TYPE_WAITSET == 46U);
    assert(NEVA_OBJECT_WAITSET == NEVA_OBJECT_TYPE_WAITSET);
    assert(VM_MADV_NORMAL == 0U);
    assert(VM_MADV_DONTNEED == 4U);
    assert(NEVA_EVENT_INDEX_NONE == UINT32_MAX);
    assert(sizeof(NevaWaitSetReadyItem) == 16U);

    // 2. WaitSet creation, typing, add/dup/mod/del, and initial-ready delivery.
    NevaWaitSet* ws = waitset_create(16);
    assert(ws != NULL);
    assert(ws->base.type == NEVA_OBJECT_WAITSET);
    object_acquire(&ws->base);

    NevaEvent* ev0 = event_create(0, 1);
    NevaEvent* ev1 = event_create(1, 1); // Already ready on ADD!
    assert(ev0 != NULL && ev1 != NULL);
    object_acquire(&ev0->base);
    object_acquire(&ev1->base);

    assert(waitset_add(ws, ev0, 100ULL, 0x1U) == NEVA_STATUS_OK);
    assert(waitset_add(ws, ev0, 100ULL, 0x1U) == NEVA_STATUS_ALREADY_EXISTS);
    assert(waitset_add(ws, ev1, 200ULL, 0x2U) == NEVA_STATUS_OK);

    NevaWaitSetReadyItem items[4];
    uint32_t n = waitset_drain_ready(ws, items, 4);
    assert(n == 1U);
    assert(items[0].key == 200ULL && items[0].flags == 0x2U
           && items[0].status == NEVA_STATUS_OK);

    // 3. Shared max=1 event signals must notify WaitSet on BOTH OK and OVERFLOW!
    assert(event_signal(ev0, 1) == NEVA_STATUS_OK);
    n = waitset_drain_ready(ws, items, 4);
    assert(n == 1U && items[0].key == 100ULL
           && items[0].status == NEVA_STATUS_OK);

    // Counter on ev0 is still 1 (non-consuming WaitSet), so next signal returns
    // OVERFLOW — WaitSet must STILL be notified to prevent lost wakeups.
    assert(event_signal(ev0, 1) == NEVA_STATUS_OVERFLOW);
    n = waitset_drain_ready(ws, items, 4);
    assert(n == 1U && items[0].key == 100ULL
           && items[0].status == NEVA_STATUS_OK);

    // 4. waitset_mod updates key/flags and re-queues ready event.
    assert(waitset_mod(ws, ev0, 101ULL, 0x5U) == NEVA_STATUS_OK);
    n = waitset_drain_ready(ws, items, 4);
    assert(n == 1U && items[0].key == 101ULL && items[0].flags == 0x5U);

    // 5. waitset_del detaches cleanly and second del returns NOT_FOUND.
    assert(waitset_del(ws, ev1) == NEVA_STATUS_OK);
    assert(waitset_del(ws, ev1) == NEVA_STATUS_NOT_FOUND);
    assert(waitset_mod(ws, ev1, 999ULL, 0U) == NEVA_STATUS_NOT_FOUND);

    // 6. event_complete notifies WaitSet with exact terminal status.
    assert(event_complete(ev0, NEVA_STATUS_PEER_RESTARTED) == NEVA_STATUS_OK);
    n = waitset_drain_ready(ws, items, 4);
    assert(n == 1U && items[0].key == 101ULL
           && items[0].status == NEVA_STATUS_PEER_RESTARTED);

    // 7. Capability removal on WaitSet wakes waiters on wakeup_event.
    g_cap_removed_pid = 0;
    g_cap_removed_event = NULL;
    event_capability_removed((NevaEvent*)ws, 77U);
    assert(g_cap_removed_pid == 77U && g_cap_removed_event == ws->wakeup_event);

    // 8. event_wait_any_ex returns exact ready_index and ready_mask.
    NevaEvent* ev2 = event_create(0, 1);
    NevaEvent* ev3 = event_create(1, 1);
    object_acquire(&ev2->base);
    object_acquire(&ev3->base);
    NevaEvent* arr[3] = { ev2, ev3, ev1 };
    TrapFrame frame = { 0 };
    int blocked = 0;
    uint32_t ridx = 0;
    uint64_t rmask = 0;
    NevaStatus wst = event_wait_any_ex(arr, 3, &(NevaThread){ 0 },
                                       NEVA_DEADLINE_INFINITE,
                                       EVENT_WAIT_NONBLOCK, &frame, &blocked,
                                       &ridx, &rmask);
    assert(wst == NEVA_STATUS_OK && blocked == 0);
    assert(ridx == 1U && rmask == ((1ULL << 1) | (1ULL << 2)));

    // 9. WaitSet copy_to_user fault preservation (upfront, chunk 0, and multi-chunk!).
    NevaWaitSet* ws_fault = waitset_create(40);
    assert(ws_fault != NULL);
    object_acquire(&ws_fault->base);
    NevaEvent* fev[35];
    for (uint32_t i = 0U; i < 35U; i++) {
        fev[i] = event_create(0, 1);
        assert(fev[i] != NULL);
        object_acquire(&fev[i]->base);
        assert(waitset_add(ws_fault, fev[i], 1000ULL + i, 0U) == NEVA_STATUS_OK);
    }
    // Signal first 3 events.
    assert(event_signal(fev[0], 1) == NEVA_STATUS_OK);
    assert(event_signal(fev[1], 1) == NEVA_STATUS_OK);
    assert(event_signal(fev[2], 1) == NEVA_STATUS_OK);

    memset(&g_cur_thread, 0, sizeof(g_cur_thread));
    g_cur_thread.id = 99U;
    g_cur_thread.address_space = &g_cur_as;
    g_handle_obj = &ws_fault->base;
    g_handle_type = NEVA_OBJECT_WAITSET;

    // 9a. Upfront inaccessible user pointer returns FAULT without losing items.
    NevaWaitSetReadyItem user_out[40];
    g_range_accessible = 0;
    g_copy_fail_after = -1;
    int64_t drained_res = waitset_drain_to_user(
        ws_fault, &g_cur_as, (uintptr_t)user_out, 4U);
    assert(drained_res == NEVA_STATUS_FAULT);
    assert(ws_fault->ready_count == 3U);

    // 9b. Mid-drain copy_to_user fault on chunk 0 re-queues ALL 3 items in FIFO order!
    g_range_accessible = 1;
    g_copy_fail_after = 0;
    drained_res = waitset_drain_to_user(
        ws_fault, &g_cur_as, (uintptr_t)user_out, 4U);
    assert(drained_res == NEVA_STATUS_FAULT);
    assert(ws_fault->ready_count == 3U);
    // Retry with working copy_to_user: receives all 3 items in exact FIFO order!
    g_copy_fail_after = -1;
    memset(user_out, 0, sizeof(user_out));
    drained_res = waitset_drain_to_user(
        ws_fault, &g_cur_as, (uintptr_t)user_out, 4U);
    assert(drained_res == 3 && user_out[0].key == 1000ULL
           && user_out[1].key == 1001ULL && user_out[2].key == 1002ULL);
    assert(ws_fault->ready_count == 0U);

    // 9c. Multi-chunk partial fault: 35 ready items, chunk 0 (32) succeeds,
    //     chunk 1 (3) faults -> returns 32 and preserves the 3 uncopied items!
    for (uint32_t i = 0U; i < 35U; i++) {
        (void)event_signal(fev[i], 1);
    }
    assert(ws_fault->ready_count == 35U);
    g_copy_fail_after = 1; // Chunk 0 succeeds, chunk 1 fails!
    memset(user_out, 0, sizeof(user_out));
    drained_res = waitset_drain_to_user(
        ws_fault, &g_cur_as, (uintptr_t)user_out, 35U);
    assert(drained_res == 32 && ws_fault->ready_count == 3U);
    g_copy_fail_after = -1;
    NevaWaitSetReadyItem tail_out[8] = { 0 };
    drained_res = waitset_drain_to_user(
        ws_fault, &g_cur_as, (uintptr_t)tail_out, 8U);
    assert(drained_res == 3 && tail_out[0].key == 1032ULL
           && tail_out[1].key == 1033ULL && tail_out[2].key == 1034ULL);

    object_release(&ws_fault->base);
    for (uint32_t i = 0U; i < 35U; i++) object_release(&fev[i]->base);

    // 9d. MF-4 ABA slot-reuse regression: while copy_to_user runs unlocked and
    //     faults, a concurrent thread deletes event_A and adds unready event_B
    //     into the exact same WaitSet slot; requeue MUST NOT corrupt event_B!
    NevaWaitSet* ws_aba = waitset_create(4);
    assert(ws_aba != NULL);
    object_acquire(&ws_aba->base);
    NevaEvent* ev_a = event_create(0, 1);
    NevaEvent* ev_b = event_create(0, 1);
    assert(ev_a != NULL && ev_b != NULL);
    object_acquire(&ev_a->base);
    object_acquire(&ev_b->base);
    assert(waitset_add(ws_aba, ev_a, 0xAAAAULL, 0U) == NEVA_STATUS_OK);
    uint64_t gen_a = ws_aba->entries[0].generation;
    assert(event_complete(ev_a, NEVA_STATUS_PEER_CLOSED) == NEVA_STATUS_OK);
    assert(ws_aba->ready_count == 1U);

    g_aba_ws = ws_aba;
    g_aba_ev_a = ev_a;
    g_aba_ev_b = ev_b;
    g_range_accessible = 1;
    g_copy_fail_after = 0;
    g_copy_fault_hook = aba_recycle_slot_hook;
    NevaWaitSetReadyItem aba_out[4] = { 0 };
    int64_t aba_res = waitset_drain_to_user(
        ws_aba, &g_cur_as, (uintptr_t)aba_out, 4U);
    assert(aba_res == NEVA_STATUS_FAULT);
    assert(ws_aba->ready_count == 0U);
    assert(ws_aba->entries[0].active == 1U
           && ws_aba->entries[0].event == ev_b
           && ws_aba->entries[0].key == 0xBBBBULL
           && ws_aba->entries[0].ready == 0U
           && ws_aba->entries[0].ready_status == NEVA_STATUS_OK
           && ws_aba->entries[0].generation > gen_a);
    g_copy_fail_after = -1;
    object_release(&ws_aba->base);
    object_release(&ev_a->base);
    object_release(&ev_b->base);

    // 10. Non-blocking deadline == 0 poll for service_deadline_expired,
    //     service_syscall_wait, and service_syscall_recv!
    g_uptime_ms = 500ULL;
    assert(service_deadline_expired(0ULL) == 0);
    assert(service_deadline_expired(NEVA_DEADLINE_INFINITE) == 0);
    assert(service_deadline_expired(1ULL) == 1);
    assert(service_deadline_expired(500ULL * 1000000ULL) == 1);
    assert(service_deadline_expired(501ULL * 1000000ULL) == 0);

    // 10a. service_syscall_wait(ANY, deadline=0): returns WOULD_BLOCK when empty,
    //      and returns completed slot immediately when a call is already completed!
    NevaServicePort poll_port = { 0 };
    object_init_typed(&poll_port.base, NULL, NEVA_OBJECT_SERVICE_PORT);
    object_acquire(&poll_port.base);
    poll_port.queue_limit = 8;
    poll_port.inflight_limit = 8;
    poll_port.generation = 1U;
    ServiceCall poll_calls[8] = { 0 };
    poll_port.calls = poll_calls;
    spinlock_init(&poll_port.lock);

    NevaThread wait_caller = { .id = 42U };
    TrapFrame wait_frame = { 0 };
    wait_frame.x[0] = UINT64_MAX;
    wait_frame.x[1] = 0ULL; // deadline == 0 non-blocking poll
    assert(service_syscall_wait(&wait_frame, &wait_caller) == 0);
    assert((NevaStatus)(int64_t)wait_frame.x[0] == NEVA_STATUS_WOULD_BLOCK);

    // Past nonzero deadline still returns TIMED_OUT.
    wait_frame.x[0] = UINT64_MAX;
    wait_frame.x[1] = 1ULL;
    assert(service_syscall_wait(&wait_frame, &wait_caller) == 0);
    assert((NevaStatus)(int64_t)wait_frame.x[0] == NEVA_STATUS_TIMED_OUT);

    // Place a completed async call in slot 0 and poll with deadline == 0!
    uint64_t completed_inv = service_make_invocation_id(
        1U, &poll_port.next_invocation, 0U);
    service_port_ensure_init_locked(&poll_port);
    poll_port.free_mask = service_port_full_mask(&poll_port) & ~1U;
    poll_calls[0] = (ServiceCall){
        .state = SERVICE_CALL_COMPLETED,
        .asynchronous = 1U,
        .async_slot = 0U,
        .caller_pid = 42U,
        .invocation_id = completed_inv,
        .result = 0x1234ULL,
        .reply_handle = 7U,
    };
    object_acquire(&poll_port.base); // call ownership
    object_acquire(&poll_port.base); // async slot ownership
    wait_caller.service_async_ports[0] = &poll_port;
    wait_caller.service_async_invocations[0] = completed_inv;
    wait_frame.x[0] = UINT64_MAX;
    wait_frame.x[1] = 0ULL;
    assert(service_syscall_wait(&wait_frame, &wait_caller) == 0);
    assert(wait_frame.x[0] == 0ULL && wait_frame.x[1] == 0x1234ULL
           && wait_frame.x[2] == 7ULL);

    // 10b. service_syscall_recv(binding, deadline=0): returns WOULD_BLOCK when
    //      queue empty (NOT TIMED_OUT!), and dequeues queued call immediately!
    NevaEvent* recv_ev = event_create(0, 1);
    object_acquire(&recv_ev->base);
    NevaServiceBinding poll_binding = {
        .port = &poll_port,
        .receive_event = recv_ev,
        .owner_pid = 99U,
        .generation = 1U,
        .state = NEVA_SERVICE_BINDING_CURRENT,
    };
    object_init_typed(&poll_binding.base, NULL, NEVA_OBJECT_SERVICE_BINDING);
    object_acquire(&poll_binding.base);
    poll_port.current_binding = &poll_binding;
    g_handle_obj = &poll_binding.base;
    g_handle_type = NEVA_OBJECT_SERVICE_BINDING;

    NevaThread recv_server = { .id = 99U };
    TrapFrame recv_frame = { 0 };
    recv_frame.x[0] = 1U;
    recv_frame.x[1] = 0ULL; // deadline == 0 non-blocking poll
    assert(service_syscall_recv(&recv_frame, &recv_server) == 0);
    assert((NevaStatus)(int64_t)recv_frame.x[0] == NEVA_STATUS_WOULD_BLOCK);

    // Enqueue one call and poll again with deadline == 0 -> delivers immediately!
    uint32_t qslot = service_port_alloc_slot_locked(&poll_port);
    assert(qslot != SERVICE_QUEUE_INDEX_NONE);
    uint64_t qinv = service_make_invocation_id(
        1U, &poll_port.next_invocation, qslot);
    poll_calls[qslot] = (ServiceCall){
        .queue_sequence = 1ULL,
        .state = SERVICE_CALL_QUEUED,
        .caller_pid = 77U,
        .caller_tgid = 77U,
        .method = 5U,
        .invocation_id = qinv,
        .arg0 = 0xABCDULL,
    };
    service_port_enqueue_slot_locked(&poll_port, qslot);
    poll_port.queued_calls = 1U;
    memset(&recv_frame, 0, sizeof(recv_frame));
    recv_frame.x[0] = 1U;
    recv_frame.x[1] = 0ULL;
    assert(service_syscall_recv(&recv_frame, &recv_server) == 0);
    assert((NevaStatus)(int64_t)recv_frame.x[0] == NEVA_STATUS_OK
           && recv_frame.x[1] == qinv && recv_frame.x[2] == 5U
           && recv_frame.x[3] == 0xABCDULL);
    object_release(&recv_ev->base);

    // 11. Teardown releases all watched events and completes wakeup_event.
    g_completed_wakeup = 0;
    g_completed_status = NEVA_STATUS_OK;
    object_release(&ws->base);
    assert(g_completed_wakeup == 1U
           && g_completed_status == NEVA_STATUS_PEER_CLOSED);
    object_release(&ev0->base);
    object_release(&ev1->base);
    object_release(&ev2->base);
    object_release(&ev3->base);

    puts("waitset_test: PASS");
    return 0;
}
