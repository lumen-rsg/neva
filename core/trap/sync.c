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

TrapSyscallResult trap_sys_event_wait_any(TrapFrame* frame) {
    NevaThread* current = scheduler_current_thread();
    uint64_t handles_va = frame->x[0];
    uint64_t count = frame->x[1];
    uint64_t deadline_ns = frame->x[2];
    uint64_t flags = frame->x[3];
    if (!current || !current->address_space || count == 0
        || count > NEVA_EVENT_WAIT_ANY_MAX || flags > UINT32_MAX) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        return trap_syscall_continue();
    }

    uint32_t handles[NEVA_EVENT_WAIT_ANY_MAX];
    if (copy_from_user(current->address_space, handles, (uintptr_t)handles_va,
                       (size_t)count * sizeof(uint32_t)) < 0) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_FAULT;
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
            return trap_syscall_continue();
        }
        objects[acquired] = object;
        events[acquired] = (NevaEvent*)object;
        acquired++;
    }

    int blocked = 0;
    NevaStatus status = event_wait_any(
        events, acquired, current, deadline_ns, (uint32_t)flags,
        frame, &blocked);
    for (uint32_t i = 0; i < acquired; i++) {
        object_release(objects[i]);
    }
    if (blocked) return trap_syscall_switch(scheduler_switch((uint64_t)frame));
    frame->x[0] = (uint64_t)(int64_t)status;
    return trap_syscall_continue();
}
