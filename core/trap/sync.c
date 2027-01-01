#include "trap_internal.h"
#include "../byte_stream.h"
#include "event.h"
#include "handle.h"
#include "neva_abi.h"
#include "user_access.h"

void trap_sys_byte_stream_create(TrapFrame* frame) {
    neva_handle_t reader = 0;
    neva_handle_t writer = 0;
    NevaStatus status = NEVA_STATUS_INVALID_ARGUMENT;
    if (frame->x[0] == 0 && frame->x[1] == 0 && frame->x[2] == 0) {
        status = byte_stream_create(scheduler_current_thread(), &reader, &writer);
    }
    frame->x[0] = (uint64_t)(int64_t)status;
    frame->x[1] = reader;
    frame->x[2] = writer;
}

void trap_sys_event_create(TrapFrame* frame) {
    uint64_t initial_count = frame->x[0];
    uint64_t maximum_count = frame->x[1];
    if (frame->x[2] != 0 || maximum_count == 0
        || initial_count > maximum_count) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        return;
    }
    NevaEvent* event = event_create(initial_count, maximum_count);
    if (!event) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
        return;
    }
    neva_handle_t handle = process_handle_register(
        scheduler_current_thread(), &event->base, HANDLE_RIGHT_ALL);
    if (handle == NEVA_INVALID_HANDLE) {
        event->base.vtable->destroy(&event->base);
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
        return;
    }
    frame->x[0] = handle;
}

void trap_sys_event_signal(TrapFrame* frame) {
    if (frame->x[0] > UINT32_MAX) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
        return;
    }
    NevaObject* object = process_handle_acquire_typed(
        scheduler_current_thread(), (neva_handle_t)frame->x[0],
        HANDLE_RIGHT_WRITE, NEVA_OBJECT_EVENT, NULL);
    if (!object) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
        return;
    }
    NevaStatus status = event_signal((NevaEvent*)object, frame->x[1]);
    object_release(object);
    frame->x[0] = (uint64_t)(int64_t)status;
}

TrapSyscallResult trap_sys_event_wait(TrapFrame* frame) {
    NevaThread* current = scheduler_current_thread();
    if (frame->x[0] > UINT32_MAX || frame->x[2] > UINT32_MAX) {
        frame->x[0] = frame->x[0] > UINT32_MAX
            ? (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE
            : (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        return trap_syscall_continue();
    }
    NevaObject* object = process_handle_acquire_typed(
        current, (neva_handle_t)frame->x[0], HANDLE_RIGHT_READ,
        NEVA_OBJECT_EVENT, NULL);
    if (!object) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
        return trap_syscall_continue();
    }
    int blocked = 0;
    NevaStatus status = event_wait(
        (NevaEvent*)object, current, frame->x[1], (uint32_t)frame->x[2],
        frame, &blocked);
    object_release(object);
    if (blocked) return trap_syscall_switch(scheduler_switch((uint64_t)frame));
    frame->x[0] = (uint64_t)(int64_t)status;
    return trap_syscall_continue();
}

static TrapSyscallResult trap_sys_event_wait_any_common(TrapFrame* frame,
                                                        int extended) {
    NevaThread* current = scheduler_current_thread();
    uint64_t handles_va = frame->x[0];
    uint64_t count = frame->x[1];
    uint64_t deadline_ns = frame->x[2];
    uint64_t flags = frame->x[3];
    if (!current || !current->address_space || count == 0
        || count > NEVA_EVENT_WAIT_ANY_MAX || flags > UINT32_MAX) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        if (extended) {
            frame->x[1] = NEVA_EVENT_INDEX_NONE;
            frame->x[2] = 0U;
        }
        return trap_syscall_continue();
    }

    uint32_t handles[NEVA_EVENT_WAIT_ANY_MAX];
    if (copy_from_user(current->address_space, handles, (uintptr_t)handles_va,
                       (size_t)count * sizeof(uint32_t)) < 0) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_FAULT;
        if (extended) {
            frame->x[1] = NEVA_EVENT_INDEX_NONE;
            frame->x[2] = 0U;
        }
        return trap_syscall_continue();
    }

    NevaObject* objects[NEVA_EVENT_WAIT_ANY_MAX];
    NevaEvent* events[NEVA_EVENT_WAIT_ANY_MAX];
    uint32_t acquired = 0;
    for (uint32_t i = 0; i < (uint32_t)count; i++) {
        NevaObject* object = process_handle_acquire_typed(
            current, handles[i], HANDLE_RIGHT_READ, NEVA_OBJECT_EVENT, NULL);
        if (!object) {
            for (uint32_t j = 0; j < acquired; j++) {
                object_release(objects[j]);
            }
            frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
            if (extended) {
                frame->x[1] = NEVA_EVENT_INDEX_NONE;
                frame->x[2] = 0U;
            }
            return trap_syscall_continue();
        }
        objects[acquired] = object;
        events[acquired] = (NevaEvent*)object;
        acquired++;
    }

    int blocked = 0;
    uint32_t ready_index = NEVA_EVENT_INDEX_NONE;
    uint64_t ready_mask = 0U;
    NevaStatus status = extended
        ? event_wait_any_ex(events, acquired, current, deadline_ns,
                            (uint32_t)flags, frame, &blocked,
                            &ready_index, &ready_mask)
        : event_wait_any(events, acquired, current, deadline_ns,
                         (uint32_t)flags, frame, &blocked);
    for (uint32_t i = 0; i < acquired; i++) {
        object_release(objects[i]);
    }
    if (blocked) return trap_syscall_switch(scheduler_switch((uint64_t)frame));
    frame->x[0] = (uint64_t)(int64_t)status;
    if (extended) {
        frame->x[1] = ready_index;
        frame->x[2] = ready_mask;
    }
    return trap_syscall_continue();
}

TrapSyscallResult trap_sys_event_wait_any(TrapFrame* frame) {
    return trap_sys_event_wait_any_common(frame, 0);
}

TrapSyscallResult trap_sys_event_wait_any_ex(TrapFrame* frame) {
    return trap_sys_event_wait_any_common(frame, 1);
}

void trap_sys_waitset_create(TrapFrame* frame) {
    uint64_t capacity = frame->x[0];
    uint64_t flags = frame->x[1];
    if (flags != 0U || capacity > NEVA_WAITSET_MAX_ENTRIES) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        return;
    }
    uint32_t cap = capacity == 0U ? NEVA_WAITSET_MAX_ENTRIES : (uint32_t)capacity;
    NevaWaitSet* set = waitset_create(cap);
    if (!set) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
        return;
    }
    neva_handle_t handle = process_handle_register(
        scheduler_current_thread(), &set->base, HANDLE_RIGHT_ALL);
    if (handle == NEVA_INVALID_HANDLE) {
        set->base.vtable->destroy(&set->base);
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
        return;
    }
    frame->x[0] = handle;
}

void trap_sys_waitset_ctl(TrapFrame* frame) {
    NevaThread* current = scheduler_current_thread();
    uint64_t ws_handle = frame->x[0];
    uint64_t op = frame->x[1];
    uint64_t ev_handle = frame->x[2];
    uint64_t key = frame->x[3];
    uint64_t flags = frame->x[4];

    if (ws_handle > UINT32_MAX || ev_handle > UINT32_MAX) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
        return;
    }
    if ((op != NEVA_WAITSET_CTL_ADD && op != NEVA_WAITSET_CTL_MOD
         && op != NEVA_WAITSET_CTL_DEL)
        || flags > UINT32_MAX) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        return;
    }

    NevaObject* ws_obj = process_handle_acquire_typed(
        current, (neva_handle_t)ws_handle, HANDLE_RIGHT_WRITE,
        NEVA_OBJECT_WAITSET, NULL);
    if (!ws_obj) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
        return;
    }
    NevaObject* ev_obj = process_handle_acquire_typed(
        current, (neva_handle_t)ev_handle, HANDLE_RIGHT_READ,
        NEVA_OBJECT_EVENT, NULL);
    if (!ev_obj) {
        object_release(ws_obj);
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
        return;
    }

    NevaStatus status;
    if (op == NEVA_WAITSET_CTL_ADD) {
        status = waitset_add((NevaWaitSet*)ws_obj, (NevaEvent*)ev_obj,
                             key, (uint32_t)flags);
    } else if (op == NEVA_WAITSET_CTL_MOD) {
        status = waitset_mod((NevaWaitSet*)ws_obj, (NevaEvent*)ev_obj,
                             key, (uint32_t)flags);
    } else {
        status = waitset_del((NevaWaitSet*)ws_obj, (NevaEvent*)ev_obj);
    }

    object_release(ev_obj);
    object_release(ws_obj);
    frame->x[0] = (uint64_t)(int64_t)status;
}

static uint32_t waitset_pop_chunk(NevaWaitSet* set,
                                  NevaWaitSetEntry** popped_out,
                                  uint64_t* popped_gen_out,
                                  NevaWaitSetReadyItem* items_out,
                                  uint32_t max_items) {
    uint32_t got = 0U;
    uint64_t irq = spinlock_acquire_irqsave(&set->lock);
    while (got < max_items && set->ready_head != NULL) {
        NevaWaitSetEntry* e = set->ready_head;
        if (e->ready_prev) e->ready_prev->ready_next = e->ready_next;
        else set->ready_head = e->ready_next;
        if (e->ready_next) e->ready_next->ready_prev = e->ready_prev;
        else set->ready_tail = e->ready_prev;
        e->ready_prev = NULL;
        e->ready_next = NULL;
        e->ready = 0U;
        if (set->ready_count > 0U) set->ready_count--;

        NevaStatus st = e->event ? event_state_peek(e->event) : e->ready_status;
        if (st == NEVA_STATUS_WOULD_BLOCK) st = e->ready_status;
        popped_out[got] = e;
        popped_gen_out[got] = e->generation;
        items_out[got].key = e->key;
        items_out[got].flags = e->flags;
        items_out[got].status = (int32_t)st;
        got++;
    }
    spinlock_release(&set->lock);
    spinlock_irq_restore(irq);
    return got;
}

static void waitset_requeue_chunk(NevaWaitSet* set,
                                  NevaWaitSetEntry* const* popped,
                                  const uint64_t* popped_gen,
                                  const NevaWaitSetReadyItem* items,
                                  uint32_t count) {
    if (!set || !popped || !popped_gen || !items || count == 0U) return;
    NevaEvent* wake = NULL;
    uint64_t irq = spinlock_acquire_irqsave(&set->lock);
    if (!set->destroyed) {
        uint32_t prev_ready = set->ready_count;
        for (uint32_t i = count; i > 0U; i--) {
            NevaWaitSetEntry* e = popped[i - 1U];
            if (!e->active || e->ready || e->set != set
                || e->generation != popped_gen[i - 1U]) {
                continue;
            }
            e->ready_status = (NevaStatus)items[i - 1U].status;
            e->ready = 1U;
            e->ready_prev = NULL;
            e->ready_next = set->ready_head;
            if (set->ready_head) set->ready_head->ready_prev = e;
            else set->ready_tail = e;
            set->ready_head = e;
            set->ready_count++;
        }
        if (prev_ready == 0U && set->ready_count > 0U && set->wakeup_event) {
            wake = (NevaEvent*)object_acquire(&set->wakeup_event->base);
        }
    }
    spinlock_release(&set->lock);
    spinlock_irq_restore(irq);
    if (wake) {
        (void)event_signal(wake, 1U);
        object_release(&wake->base);
    }
}

static int64_t waitset_drain_to_user(NevaWaitSet* set, AddressSpace* as,
                                     uintptr_t out_va, uint32_t max_items) {
    if (!set || !as || max_items == 0U) return 0;
    if (!user_range_accessible(as, out_va, sizeof(NevaWaitSetReadyItem), 1)) {
        return NEVA_STATUS_FAULT;
    }
    NevaWaitSetReadyItem chunk[32];
    NevaWaitSetEntry* popped[32];
    uint64_t popped_gen[32];
    uint32_t total = 0U;
    while (total < max_items) {
        uint32_t want = max_items - total;
        if (want > 32U) want = 32U;
        uint32_t got = waitset_pop_chunk(set, popped, popped_gen, chunk, want);
        if (got == 0U) break;
        if (copy_to_user(as,
                         out_va + (size_t)total * sizeof(NevaWaitSetReadyItem),
                         chunk,
                         (size_t)got * sizeof(NevaWaitSetReadyItem)) < 0) {
            waitset_requeue_chunk(set, popped, popped_gen, chunk, got);
            return total > 0U ? (int64_t)total : (int64_t)NEVA_STATUS_FAULT;
        }
        total += got;
        if (got < want) break;
    }
    return (int64_t)total;
}

void waitset_syscall_wait_resume(TrapFrame* frame, NevaThread* thread) {
    if (!frame || !thread) return;
    neva_handle_t ws_handle = thread->waitset_resume_handle;
    uintptr_t out_va = thread->waitset_resume_out_va;
    uint32_t max_items = thread->waitset_resume_max_items;
    thread->waitset_resume_handle = NEVA_INVALID_HANDLE;
    thread->waitset_resume_out_va = 0;
    thread->waitset_resume_max_items = 0;

    if (ws_handle == NEVA_INVALID_HANDLE
        || (NevaStatus)(int64_t)frame->x[0] != NEVA_STATUS_OK) {
        return;
    }
    if (!thread->address_space || max_items == 0U) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        return;
    }
    if (max_items > NEVA_WAITSET_MAX_ENTRIES) {
        max_items = NEVA_WAITSET_MAX_ENTRIES;
    }

    NevaObject* ws_obj = process_handle_acquire_typed(
        thread, ws_handle, HANDLE_RIGHT_READ, NEVA_OBJECT_WAITSET, NULL);
    if (!ws_obj) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
        return;
    }
    int64_t copied = waitset_drain_to_user(
        (NevaWaitSet*)ws_obj, thread->address_space, out_va, max_items);
    object_release(ws_obj);
    frame->x[0] = (uint64_t)copied;
}

TrapSyscallResult trap_sys_waitset_wait(TrapFrame* frame) {
    NevaThread* current = scheduler_current_thread();
    if (current) {
        current->waitset_resume_handle = NEVA_INVALID_HANDLE;
        current->waitset_resume_out_va = 0;
        current->waitset_resume_max_items = 0;
    }
    uint64_t ws_handle = frame->x[0];
    uint64_t out_items_va = frame->x[1];
    uint64_t max_items = frame->x[2];
    uint64_t deadline_ns = frame->x[3];
    uint64_t flags = frame->x[4];
    uint64_t signal_epoch = frame->x[5];

    if (ws_handle > UINT32_MAX) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
        return trap_syscall_continue();
    }
    if (!current || !current->address_space
        || max_items == 0U || max_items > NEVA_WAITSET_MAX_ENTRIES
        || flags > UINT32_MAX
        || ((uint32_t)flags & ~(EVENT_WAIT_NONBLOCK | EVENT_WAIT_SIGNAL_EPOCH))
               != 0U) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        return trap_syscall_continue();
    }
    size_t out_bytes = (size_t)max_items * sizeof(NevaWaitSetReadyItem);
    if (out_items_va == 0U || out_items_va > MMU_USER_VA_TOP
        || out_bytes > (size_t)(MMU_USER_VA_TOP - out_items_va)
        || !user_range_accessible(current->address_space,
                                  (uintptr_t)out_items_va,
                                  sizeof(NevaWaitSetReadyItem), 1)) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_FAULT;
        return trap_syscall_continue();
    }

    NevaObject* ws_obj = process_handle_acquire_typed(
        current, (neva_handle_t)ws_handle, HANDLE_RIGHT_READ,
        NEVA_OBJECT_WAITSET, NULL);
    if (!ws_obj) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
        return trap_syscall_continue();
    }
    NevaWaitSet* set = (NevaWaitSet*)ws_obj;

    for (uint32_t attempt = 0; attempt < 2U; attempt++) {
        int64_t copied = waitset_drain_to_user(
            set, current->address_space, (uintptr_t)out_items_va,
            (uint32_t)max_items);
        if (copied != 0) {
            object_release(ws_obj);
            frame->x[0] = (uint64_t)copied;
            return trap_syscall_continue();
        }
        int blocked = 0;
        current->waitset_resume_handle = (neva_handle_t)ws_handle;
        current->waitset_resume_out_va = (uintptr_t)out_items_va;
        current->waitset_resume_max_items = (uint32_t)max_items;
        NevaStatus wst = waitset_wait_wakeup_epoch(
            set, current, deadline_ns, (uint32_t)flags, signal_epoch,
            frame, &blocked);
        if (blocked) {
            object_release(ws_obj);
            return trap_syscall_switch(scheduler_switch((uint64_t)frame));
        }
        current->waitset_resume_handle = NEVA_INVALID_HANDLE;
        current->waitset_resume_out_va = 0;
        current->waitset_resume_max_items = 0;
        if (wst != NEVA_STATUS_OK) {
            object_release(ws_obj);
            frame->x[0] = (uint64_t)(int64_t)wst;
            return trap_syscall_continue();
        }
    }

    object_release(ws_obj);
    frame->x[0] = ((uint32_t)flags & EVENT_WAIT_NONBLOCK) != 0U
        ? (uint64_t)(int64_t)NEVA_STATUS_WOULD_BLOCK : 0ULL;
    return trap_syscall_continue();
}
