#include "event.h"

#include <stddef.h>

extern void* kmalloc(size_t size);
extern void kfree(void* pointer);

// Cacheline-isolated attach lock serializing NevaEvent.waitset_head lists.
// Canonical lock order: WaitSet.lock -> g_waitset_attach_lock.
// Neither lock is ever held across scheduler_event_* or object_release().
typedef struct {
    _Alignas(64) SpinLock lock;
    uint8_t _pad[64U - sizeof(SpinLock)];
} WaitSetAlignedLock;

static WaitSetAlignedLock g_waitset_attach_lock = { 0 };

static int waitset_try_acquire(NevaObject* obj) {
    if (!obj) return 0;
    uint32_t cur = __atomic_load_n(&obj->ref_count, __ATOMIC_RELAXED);
    while (cur != 0U) {
        if (__atomic_compare_exchange_n(&obj->ref_count, &cur, cur + 1U, 0,
                                        __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
            return 1;
        }
    }
    return 0;
}

static void waitset_ready_push_locked(NevaWaitSet* set,
                                      NevaWaitSetEntry* entry,
                                      NevaStatus status) {
    entry->ready_status = status;
    if (entry->ready) return;
    entry->ready = 1U;
    entry->ready_prev = set->ready_tail;
    entry->ready_next = NULL;
    if (set->ready_tail) set->ready_tail->ready_next = entry;
    else set->ready_head = entry;
    set->ready_tail = entry;
    set->ready_count++;
}

static void waitset_ready_unlink_locked(NevaWaitSet* set,
                                        NevaWaitSetEntry* entry) {
    if (!entry->ready) return;
    if (entry->ready_prev) entry->ready_prev->ready_next = entry->ready_next;
    else if (set->ready_head == entry) set->ready_head = entry->ready_next;
    if (entry->ready_next) entry->ready_next->ready_prev = entry->ready_prev;
    else if (set->ready_tail == entry) set->ready_tail = entry->ready_prev;
    entry->ready_prev = NULL;
    entry->ready_next = NULL;
    entry->ready = 0U;
    if (set->ready_count > 0U) set->ready_count--;
}

static void waitset_attach_locked(NevaEvent* event, NevaWaitSetEntry* entry) {
    entry->event_prev = NULL;
    entry->event_next = event->waitset_head;
    if (event->waitset_head) event->waitset_head->event_prev = entry;
    __atomic_store_n(&event->waitset_head, entry, __ATOMIC_RELEASE);
}

static void waitset_detach_locked(NevaEvent* event, NevaWaitSetEntry* entry) {
    if (entry->event_prev) {
        entry->event_prev->event_next = entry->event_next;
    } else if (event->waitset_head == entry) {
        __atomic_store_n(&event->waitset_head, entry->event_next,
                         __ATOMIC_RELEASE);
    }
    if (entry->event_next) {
        entry->event_next->event_prev = entry->event_prev;
    }
    entry->event_prev = NULL;
    entry->event_next = NULL;
}

typedef struct {
    NevaWaitSet* set;
    NevaWaitSetEntry* entry;
} WaitSetPendingNotify;

static void waitset_deliver_batch(NevaEvent* event, NevaStatus status,
                                  const WaitSetPendingNotify* batch,
                                  uint32_t count) {
    for (uint32_t i = 0; i < count; i++) {
        NevaWaitSet* set = batch[i].set;
        NevaWaitSetEntry* entry = batch[i].entry;
        NevaEvent* wake = NULL;

        uint64_t set_irq = spinlock_acquire_irqsave(&set->lock);
        if (!set->destroyed && entry->active && entry->event == event) {
            int was_empty = (set->ready_count == 0U);
            waitset_ready_push_locked(set, entry, status);
            if (was_empty && set->wakeup_event) {
                wake = (NevaEvent*)object_acquire(&set->wakeup_event->base);
            }
        }
        spinlock_release(&set->lock);
        spinlock_irq_restore(set_irq);

        if (wake) {
            (void)event_signal(wake, 1);
            object_release(&wake->base);
        }
        object_release(&set->base);
    }
}

__attribute__((noinline))
static void waitset_notify_event(NevaEvent* event, NevaStatus status,
                                 int detach_all) {
    if (!event) return;
    WaitSetPendingNotify stack_buf[16];

    if (detach_all) {
        // Drain in bounded batches until every attached waitset is detached
        // and notified (zero silent drops even with >16 waitsets).
        for (;;) {
            uint32_t count = 0U;
            uint64_t attach_irq =
                spinlock_acquire_irqsave(&g_waitset_attach_lock.lock);
            while (count < 16U && event->waitset_head != NULL) {
                NevaWaitSetEntry* cur = event->waitset_head;
                NevaWaitSet* set = cur->set;
                waitset_detach_locked(event, cur);
                if (set && waitset_try_acquire(&set->base)) {
                    stack_buf[count].set = set;
                    stack_buf[count].entry = cur;
                    count++;
                }
            }
            int more = (event->waitset_head != NULL);
            spinlock_release(&g_waitset_attach_lock.lock);
            spinlock_irq_restore(attach_irq);
            if (count > 0U) {
                waitset_deliver_batch(event, status, stack_buf, count);
            }
            if (!more) return;
        }
    }

    // Common fast path: <= 16 attached waitsets use stack buffer with zero
    // heap allocation. If > 16 waitsets watch the same event, allocate an
    // exact buffer outside the lock so no waiter is silently dropped.
    WaitSetPendingNotify* buf = stack_buf;
    uint32_t cap = 16U;
    uint32_t count = 0U;

    for (;;) {
        uint32_t total = 0U;
        uint64_t attach_irq =
            spinlock_acquire_irqsave(&g_waitset_attach_lock.lock);
        for (NevaWaitSetEntry* cur = event->waitset_head; cur;
             cur = cur->event_next) {
            total++;
        }
        if (total <= cap) {
            count = 0U;
            for (NevaWaitSetEntry* cur = event->waitset_head; cur;
                 cur = cur->event_next) {
                NevaWaitSet* set = cur->set;
                if (set && waitset_try_acquire(&set->base)) {
                    buf[count].set = set;
                    buf[count].entry = cur;
                    count++;
                }
            }
            spinlock_release(&g_waitset_attach_lock.lock);
            spinlock_irq_restore(attach_irq);
            break;
        }
        spinlock_release(&g_waitset_attach_lock.lock);
        spinlock_irq_restore(attach_irq);

        uint32_t next_cap = total + 8U;
        WaitSetPendingNotify* next_buf = (WaitSetPendingNotify*)kmalloc(
            (size_t)next_cap * sizeof(WaitSetPendingNotify));
        if (!next_buf) {
            // OOM fallback: notify as many waitsets as fit in the current buffer.
            attach_irq = spinlock_acquire_irqsave(&g_waitset_attach_lock.lock);
            count = 0U;
            for (NevaWaitSetEntry* cur = event->waitset_head;
                 cur && count < cap; cur = cur->event_next) {
                NevaWaitSet* set = cur->set;
                if (set && waitset_try_acquire(&set->base)) {
                    buf[count].set = set;
                    buf[count].entry = cur;
                    count++;
                }
            }
            spinlock_release(&g_waitset_attach_lock.lock);
            spinlock_irq_restore(attach_irq);
            break;
        }
        if (buf != stack_buf) kfree(buf);
        buf = next_buf;
        cap = next_cap;
    }

    if (count > 0U) waitset_deliver_batch(event, status, buf, count);
    if (buf != stack_buf) kfree(buf);
}

static void event_destroy_object(NevaObject* object) {
    NevaEvent* event = (NevaEvent*)object;
    if (__builtin_expect(
            __atomic_load_n(&event->waitset_head, __ATOMIC_ACQUIRE) != NULL,
            0)) {
        waitset_notify_event(event, NEVA_STATUS_PEER_CLOSED, 1);
    }
    // ref_count has already reached 0 with ACQ_REL ordering, so no concurrent
    // waiter can attach after this point. Skip g_sched_lock when no waiters
    // remain (NV-H17).
    if (__atomic_load_n(&event->wait_head, __ATOMIC_ACQUIRE) == NULL
        && __atomic_load_n(&event->any_head, __ATOMIC_ACQUIRE) == NULL) {
        event_state_mark_destroyed(event);
        kfree(event);
        return;
    }
    scheduler_event_destroy(event);
    kfree(event);
}

static const INevaObjectVTable event_vtable = {
    .destroy = event_destroy_object,
    .get_type = NULL,
    .rpc = NULL,
};

NevaEvent* event_create(uint64_t initial_count, uint64_t maximum_count) {
    if (maximum_count == 0 || initial_count > maximum_count) return NULL;

    NevaEvent* event = (NevaEvent*)kmalloc(sizeof(NevaEvent));
    if (!event) return NULL;

    object_init_typed(&event->base, &event_vtable, NEVA_OBJECT_EVENT);
    event->counter = initial_count;
    event->maximum = maximum_count;
    event->wait_head = NULL;
    event->wait_tail = NULL;
    event->any_head = NULL;
    event->any_tail = NULL;
    event->waitset_head = NULL;
    event->wait_count = 0;
    event->completion_status = NEVA_STATUS_OK;
    event->destroyed = 0;
    event->completed = 0;
    return event;
}

NevaStatus event_signal(NevaEvent* event, uint64_t count) {
    if (!event || count == 0) return NEVA_STATUS_INVALID_ARGUMENT;
    NevaStatus status = scheduler_event_signal(event, count);
    if ((status == NEVA_STATUS_OK || status == NEVA_STATUS_OVERFLOW)
        && __builtin_expect(
            __atomic_load_n(&event->waitset_head, __ATOMIC_ACQUIRE) != NULL,
            0)) {
        waitset_notify_event(event, NEVA_STATUS_OK, 0);
    }
    return status;
}

NevaStatus event_complete(NevaEvent* event, NevaStatus status) {
    if (!event || (status != NEVA_STATUS_OK && status != NEVA_STATUS_IO
                   && status != NEVA_STATUS_BUSY
                   && status != NEVA_STATUS_PEER_CLOSED
                   && status != NEVA_STATUS_PEER_RESTARTED
                   && status != NEVA_STATUS_CANCELLED)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaStatus result = scheduler_event_complete(event, status);
    if (result == NEVA_STATUS_OK
        && __builtin_expect(
            __atomic_load_n(&event->waitset_head, __ATOMIC_ACQUIRE) != NULL,
            0)) {
        waitset_notify_event(event, status, 0);
    }
    return result;
}

NevaStatus event_wait_epoch(NevaEvent* event, NevaThread* thread,
                            uint64_t deadline_ns, uint32_t flags,
                            uint64_t signal_epoch, TrapFrame* frame,
                            int* blocked_out) {
    if (!event || !thread || !frame || !blocked_out
        || (flags & ~EVENT_WAIT_FLAGS_MASK) != 0
        || ((flags & EVENT_WAIT_PEEK) && !(flags & EVENT_WAIT_NONBLOCK))) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    return scheduler_event_wait_epoch(event, thread, deadline_ns, flags,
                                      signal_epoch, frame, blocked_out);
}

NevaStatus event_wait(NevaEvent* event, NevaThread* thread,
                      uint64_t deadline_ns, uint32_t flags,
                      TrapFrame* frame, int* blocked_out) {
    if (!frame) return NEVA_STATUS_INVALID_ARGUMENT;
    return event_wait_epoch(event, thread, deadline_ns, flags, frame->x[3],
                            frame, blocked_out);
}

NevaStatus event_wait_any_ex(NevaEvent* const* events, uint32_t count,
                             NevaThread* thread, uint64_t deadline_ns,
                             uint32_t flags, TrapFrame* frame,
                             int* blocked_out, uint32_t* ready_index_out,
                             uint64_t* ready_mask_out) {
    if (ready_index_out) *ready_index_out = NEVA_EVENT_INDEX_NONE;
    if (ready_mask_out) *ready_mask_out = 0U;
    if (!events || count == 0 || count > NEVA_EVENT_WAIT_ANY_MAX
        || !thread || !frame || !blocked_out
        || (flags & ~EVENT_WAIT_FLAGS_MASK) != 0
        || ((flags & EVENT_WAIT_PEEK) && !(flags & EVENT_WAIT_NONBLOCK))) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    for (uint32_t i = 0; i < count; i++) {
        if (!events[i]) return NEVA_STATUS_INVALID_ARGUMENT;
    }
    return scheduler_event_wait_any_ex(
        events, count, thread, deadline_ns, flags, frame, blocked_out,
        ready_index_out, ready_mask_out);
}

NevaStatus event_wait_any(NevaEvent* const* events, uint32_t count,
                          NevaThread* thread, uint64_t deadline_ns,
                          uint32_t flags, TrapFrame* frame, int* blocked_out) {
    return event_wait_any_ex(events, count, thread, deadline_ns, flags, frame,
                             blocked_out, NULL, NULL);
}

void event_capability_removed(NevaEvent* event, uint32_t holder_pid) {
    if (!event || holder_pid == 0) return;
    if (event->base.type == NEVA_OBJECT_WAITSET) {
        NevaWaitSet* set = (NevaWaitSet*)event;
        NevaEvent* wake = NULL;
        uint64_t set_irq = spinlock_acquire_irqsave(&set->lock);
        if (set->wakeup_event) {
            wake = (NevaEvent*)object_acquire(&set->wakeup_event->base);
        }
        spinlock_release(&set->lock);
        spinlock_irq_restore(set_irq);
        if (wake) {
            scheduler_event_capability_removed(wake, holder_pid);
            object_release(&wake->base);
        }
        return;
    }
    // When only the caller's temporary pin exists (ref_count == 1) and neither
    // waiter queue has entries, no waiter in holder_pid can exist or be joining.
    if (__atomic_load_n(&event->base.ref_count, __ATOMIC_ACQUIRE) == 1U
        && __atomic_load_n(&event->wait_head, __ATOMIC_ACQUIRE) == NULL
        && __atomic_load_n(&event->any_head, __ATOMIC_ACQUIRE) == NULL) {
        return;
    }
    scheduler_event_capability_removed(event, holder_pid);
}

// ============================================================================
// Persistent Internal WaitSet Object (NV-H17)
// ============================================================================

static void waitset_destroy_object(NevaObject* object) {
    NevaWaitSet* set = (NevaWaitSet*)object;
    NevaEvent* wakeup = NULL;

    uint64_t set_irq = spinlock_acquire_irqsave(&set->lock);
    set->destroyed = 1U;
    wakeup = set->wakeup_event;
    set->wakeup_event = NULL;

    uint64_t attach_irq = spinlock_acquire_irqsave(&g_waitset_attach_lock.lock);
    for (uint32_t i = 0; i < set->capacity; i++) {
        NevaWaitSetEntry* e = &set->entries[i];
        if (!e->active) continue;
        if (e->event) waitset_detach_locked(e->event, e);
        waitset_ready_unlink_locked(set, e);
        e->active = 0U;
    }
    spinlock_release(&g_waitset_attach_lock.lock);
    spinlock_irq_restore(attach_irq);
    set->entry_count = 0U;
    spinlock_release(&set->lock);
    spinlock_irq_restore(set_irq);

    // Release event references outside all locks.
    for (uint32_t i = 0; i < set->capacity; i++) {
        if (set->entries[i].event) {
            object_release(&set->entries[i].event->base);
            set->entries[i].event = NULL;
        }
    }
    if (wakeup) {
        (void)event_complete(wakeup, NEVA_STATUS_PEER_CLOSED);
        object_release(&wakeup->base);
    }
    kfree(set->entries);
    kfree(set);
}

static const INevaObjectVTable waitset_vtable = {
    .destroy = waitset_destroy_object,
    .get_type = NULL,
    .rpc = NULL,
};

NevaWaitSet* waitset_create(uint32_t capacity) {
    if (capacity == 0U || capacity > NEVA_WAITSET_MAX_ENTRIES) {
        capacity = NEVA_WAITSET_MAX_ENTRIES;
    }
    NevaWaitSet* set = (NevaWaitSet*)kmalloc(sizeof(NevaWaitSet));
    if (!set) return NULL;
    NevaWaitSetEntry* entries =
        (NevaWaitSetEntry*)kmalloc(capacity * sizeof(NevaWaitSetEntry));
    if (!entries) {
        kfree(set);
        return NULL;
    }
    NevaEvent* wakeup = event_create(0, 1);
    if (!wakeup) {
        kfree(entries);
        kfree(set);
        return NULL;
    }
    object_acquire(&wakeup->base);
    object_init_typed(&set->base, &waitset_vtable, NEVA_OBJECT_WAITSET);
    spinlock_init(&set->lock);
    set->wakeup_event = wakeup;
    set->entries = entries;
    set->capacity = capacity;
    return set;
}

NevaStatus waitset_add(NevaWaitSet* set, NevaEvent* event, uint64_t key,
                       uint32_t flags) {
    if (!set || !event) return NEVA_STATUS_INVALID_ARGUMENT;

    NevaEvent* wake = NULL;
    NevaStatus status = NEVA_STATUS_OK;

    uint64_t set_irq = spinlock_acquire_irqsave(&set->lock);
    if (set->destroyed) {
        status = NEVA_STATUS_PEER_CLOSED;
    } else {
        uint32_t free_idx = set->capacity;
        for (uint32_t i = 0; i < set->capacity; i++) {
            if (set->entries[i].active) {
                if (set->entries[i].event == event) {
                    status = NEVA_STATUS_ALREADY_EXISTS;
                    break;
                }
            } else if (free_idx == set->capacity) {
                free_idx = i;
            }
        }
        if (status == NEVA_STATUS_OK && free_idx == set->capacity) {
            status = NEVA_STATUS_LIMIT_REACHED;
        }
        if (status == NEVA_STATUS_OK) {
            NevaWaitSetEntry* e = &set->entries[free_idx];
            e->set = set;
            e->event = (NevaEvent*)object_acquire(&event->base);
            e->key = key;
            e->generation++;
            e->flags = flags;
            e->ready_status = NEVA_STATUS_OK;
            e->active = 1U;
            e->ready = 0U;
            e->ready_prev = NULL;
            e->ready_next = NULL;

            uint64_t attach_irq =
                spinlock_acquire_irqsave(&g_waitset_attach_lock.lock);
            waitset_attach_locked(event, e);
            spinlock_release(&g_waitset_attach_lock.lock);
            spinlock_irq_restore(attach_irq);
            set->entry_count++;

            NevaStatus peek = event_state_peek(event);
            if (peek != NEVA_STATUS_WOULD_BLOCK) {
                int was_empty = (set->ready_count == 0U);
                waitset_ready_push_locked(set, e, peek);
                if (was_empty && set->wakeup_event) {
                    wake = (NevaEvent*)object_acquire(&set->wakeup_event->base);
                }
            }
        }
    }
    spinlock_release(&set->lock);
    spinlock_irq_restore(set_irq);

    if (wake) {
        (void)event_signal(wake, 1);
        object_release(&wake->base);
    }
    return status;
}

NevaStatus waitset_mod(NevaWaitSet* set, NevaEvent* event, uint64_t key,
                       uint32_t flags) {
    if (!set || !event) return NEVA_STATUS_INVALID_ARGUMENT;

    NevaEvent* wake = NULL;
    NevaStatus status = NEVA_STATUS_NOT_FOUND;

    uint64_t set_irq = spinlock_acquire_irqsave(&set->lock);
    if (set->destroyed) {
        status = NEVA_STATUS_PEER_CLOSED;
    } else {
        for (uint32_t i = 0; i < set->capacity; i++) {
            NevaWaitSetEntry* e = &set->entries[i];
            if (!e->active || e->event != event) continue;
            e->key = key;
            e->flags = flags;
            NevaStatus peek = event_state_peek(event);
            if (peek != NEVA_STATUS_WOULD_BLOCK) {
                int was_empty = (set->ready_count == 0U);
                waitset_ready_push_locked(set, e, peek);
                if (was_empty && set->wakeup_event) {
                    wake = (NevaEvent*)object_acquire(&set->wakeup_event->base);
                }
            }
            status = NEVA_STATUS_OK;
            break;
        }
    }
    spinlock_release(&set->lock);
    spinlock_irq_restore(set_irq);

    if (wake) {
        (void)event_signal(wake, 1);
        object_release(&wake->base);
    }
    return status;
}

NevaStatus waitset_del(NevaWaitSet* set, NevaEvent* event) {
    if (!set || !event) return NEVA_STATUS_INVALID_ARGUMENT;

    NevaEvent* released = NULL;
    NevaStatus status = NEVA_STATUS_NOT_FOUND;

    uint64_t set_irq = spinlock_acquire_irqsave(&set->lock);
    for (uint32_t i = 0; i < set->capacity; i++) {
        NevaWaitSetEntry* e = &set->entries[i];
        if (!e->active || e->event != event) continue;
        uint64_t attach_irq =
            spinlock_acquire_irqsave(&g_waitset_attach_lock.lock);
        waitset_detach_locked(event, e);
        spinlock_release(&g_waitset_attach_lock.lock);
        spinlock_irq_restore(attach_irq);
        waitset_ready_unlink_locked(set, e);
        released = e->event;
        e->event = NULL;
        e->active = 0U;
        e->generation++;
        if (set->entry_count > 0U) set->entry_count--;
        status = NEVA_STATUS_OK;
        break;
    }
    spinlock_release(&set->lock);
    spinlock_irq_restore(set_irq);

    if (released) object_release(&released->base);
    return status;
}

uint32_t waitset_drain_ready(NevaWaitSet* set,
                             NevaWaitSetReadyItem* out_items,
                             uint32_t max_items) {
    if (!set || !out_items || max_items == 0U) return 0U;
    uint32_t drained = 0U;
    uint64_t set_irq = spinlock_acquire_irqsave(&set->lock);
    while (drained < max_items && set->ready_head != NULL) {
        NevaWaitSetEntry* e = set->ready_head;
        waitset_ready_unlink_locked(set, e);
        NevaStatus st = e->event ? event_state_peek(e->event) : e->ready_status;
        if (st == NEVA_STATUS_WOULD_BLOCK) st = e->ready_status;
        out_items[drained].key = e->key;
        out_items[drained].flags = e->flags;
        out_items[drained].status = (int32_t)st;
        drained++;
    }
    spinlock_release(&set->lock);
    spinlock_irq_restore(set_irq);
    return drained;
}

NevaStatus waitset_wait_wakeup_epoch(NevaWaitSet* set, NevaThread* thread,
                                     uint64_t deadline_ns, uint32_t flags,
                                     uint64_t signal_epoch, TrapFrame* frame,
                                     int* blocked_out) {
    if (blocked_out) *blocked_out = 0;
    if (!set || !thread || !frame || !blocked_out
        || (flags & ~(EVENT_WAIT_NONBLOCK | EVENT_WAIT_SIGNAL_EPOCH)) != 0U) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaEvent* wake = NULL;
    uint64_t set_irq = spinlock_acquire_irqsave(&set->lock);
    int destroyed = set->destroyed;
    if (!destroyed && set->wakeup_event) {
        wake = (NevaEvent*)object_acquire(&set->wakeup_event->base);
    }
    spinlock_release(&set->lock);
    spinlock_irq_restore(set_irq);
    if (destroyed || !wake) return NEVA_STATUS_PEER_CLOSED;

    NevaStatus wst = event_wait_epoch(
        wake, thread, deadline_ns, flags, signal_epoch, frame, blocked_out);
    object_release(&wake->base);
    return wst;
}

NevaStatus waitset_wait_epoch(NevaWaitSet* set, NevaThread* thread,
                              uint64_t deadline_ns, uint32_t flags,
                              uint64_t signal_epoch, TrapFrame* frame,
                              NevaWaitSetReadyItem* out_items,
                              uint32_t max_items, uint32_t* out_count,
                              int* blocked_out) {
    if (out_count) *out_count = 0U;
    if (blocked_out) *blocked_out = 0;
    if (!set || !thread || !frame || !out_items || max_items == 0U
        || !out_count || !blocked_out) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }

    for (uint32_t attempt = 0; attempt < 2U; attempt++) {
        uint32_t count = waitset_drain_ready(set, out_items, max_items);
        if (count > 0U) {
            *out_count = count;
            return NEVA_STATUS_OK;
        }
        NevaStatus wst = waitset_wait_wakeup_epoch(
            set, thread, deadline_ns, flags, signal_epoch, frame, blocked_out);
        if (*blocked_out) return NEVA_STATUS_OK;
        if (wst != NEVA_STATUS_OK) return wst;
    }
    return NEVA_STATUS_WOULD_BLOCK;
}

NevaStatus waitset_wait(NevaWaitSet* set, NevaThread* thread,
                        uint64_t deadline_ns, uint32_t flags, TrapFrame* frame,
                        NevaWaitSetReadyItem* out_items, uint32_t max_items,
                        uint32_t* out_count, int* blocked_out) {
    if (!frame) return NEVA_STATUS_INVALID_ARGUMENT;
    return waitset_wait_epoch(set, thread, deadline_ns, flags, frame->x[3],
                              frame, out_items, max_items, out_count,
                              blocked_out);
}
