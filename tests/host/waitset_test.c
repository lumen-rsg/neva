#include "event.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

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

    // 9. Teardown releases all watched events and completes wakeup_event.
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
