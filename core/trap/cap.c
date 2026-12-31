#include "trap_internal.h"
#include "handle.h"
#include "neva_abi.h"
#include "process_authority.h"
#include "service_runtime.h"
#include "user_access.h"

#define SYSCALL_SERVICE_NAME_MAX 32

static int syscall_service_name_is_named(const char* name) {
    static const char expected[] = "named";
    if (!name) return 0;
    for (size_t index = 0; index < sizeof(expected); index++) {
        if (name[index] != expected[index]) return 0;
    }
    return 1;
}

static int copy_syscall_string(NevaThread* current, uintptr_t user_string,
                               char* kernel_string, size_t kernel_size) {
    if (!current || !current->address_space || user_string == 0) return -1;

    int length = copy_string_from_user(current->address_space, kernel_string,
                                       kernel_size, user_string);
    return (length > 0) ? length : -1;
}

void trap_sys_ns_register(TrapFrame* frame) {
    NevaThread* current = scheduler_current_thread();
    char name[SYSCALL_SERVICE_NAME_MAX];
    if (frame->x[1] > UINT32_MAX || frame->x[2] > UINT32_MAX) {
        frame->x[0] = (uint64_t)-1;
        return;
    }
    neva_handle_t h = (neva_handle_t)frame->x[1];
    uint32_t rights = (uint32_t)frame->x[2];

    if (copy_syscall_string(current, (uintptr_t)frame->x[0], name,
                            sizeof(name)) < 0
        || !syscall_service_name_is_named(name)
        || !service_runtime_is_bootstrap_init(current)) {
        frame->x[0] = (uint64_t)-1;
        return;
    }

    // Resolve the handle in caller's table
    uint32_t source_rights = 0;
    NevaObject* obj = process_handle_acquire(
        current, h, HANDLE_RIGHT_TRANSFER, &source_rights);
    if (!obj) {
        frame->x[0] = (uint64_t)-1;
        return;
    }

    rights &= source_rights;
    frame->x[0] = (uint64_t)(int64_t)
        service_bootstrap_catalog_publish(current, obj, rights);
    object_release(obj);
}

void trap_sys_ns_lookup(TrapFrame* frame) {
    NevaThread* current = scheduler_current_thread();
    char name[SYSCALL_SERVICE_NAME_MAX];
    uint32_t rights = 0;

    if (current->capability_sandboxed
        || copy_syscall_string(current, (uintptr_t)frame->x[0], name,
                               sizeof(name)) < 0
        || !syscall_service_name_is_named(name)) {
        frame->x[0] = NEVA_INVALID_HANDLE;
        return;
    }

    NevaObject* obj = service_bootstrap_catalog_lookup(&rights);
    if (!obj) {
        frame->x[0] = NEVA_INVALID_HANDLE;
        return;
    }

    // Register the found object in caller's handle table
    neva_handle_t h = process_handle_register(current, obj, rights);
    object_release(obj);
    frame->x[0] = h;
}

void trap_sys_revoke(TrapFrame* frame) {
    if (frame->x[0] > UINT32_MAX || frame->x[1] > UINT32_MAX) {
        frame->x[0] = (uint64_t)-1;
        return;
    }
    NevaThread* current = scheduler_current_thread();
    neva_handle_t handle = (neva_handle_t)frame->x[0];
    uint32_t target_pid = (uint32_t)frame->x[1];

    // Validate caller's handle and TRANSFER right before looking up target_pid
    // so an invalid handle (e.g. 0) cannot act as a cross-UID PID oracle.
    NevaObject* caller_obj = process_handle_acquire(
        current, handle, HANDLE_RIGHT_TRANSFER, NULL);
    if (!caller_obj) {
        frame->x[0] = (uint64_t)-1;
        return;
    }
    object_release(caller_obj);

    if (target_pid != 0U) {
        NevaThread* target = scheduler_find_by_pid(target_pid);
        if (target) {
            NevaThread* target_owner = thread_process_leader(target);
            int allowed = target_owner && target_owner->address_space != NULL
                && process_may_inspect(current, target_owner);
            uint32_t normalized_pid = target_owner ? target_owner->id : target_pid;
            scheduler_thread_release(target);
            if (!allowed) {
                frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_ACCESS_DENIED;
                return;
            }
            target_pid = normalized_pid;
        }
    }
    frame->x[0] = (uint64_t)(int64_t)process_handle_revoke(
        current, handle, target_pid);
}

void trap_sys_handle_close(TrapFrame* frame) {
    if (frame->x[0] > UINT32_MAX) {
        frame->x[0] = (uint64_t)-1;
        return;
    }
    NevaThread* current = scheduler_current_thread();
    frame->x[0] = (uint64_t)process_handle_release(
        current, (neva_handle_t)frame->x[0]);
}

void trap_sys_handle_get_flags(TrapFrame* frame) {
    if (frame->x[0] > UINT32_MAX) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
        return;
    }
    uint32_t flags = 0;
    NevaStatus status = process_handle_get_flags(
        scheduler_current_thread(), (neva_handle_t)frame->x[0],
        &flags);
    frame->x[0] = status == NEVA_STATUS_OK
        ? flags : (uint64_t)(int64_t)status;
}

void trap_sys_handle_set_flags(TrapFrame* frame) {
    if (frame->x[0] > UINT32_MAX || frame->x[1] > UINT32_MAX) {
        frame->x[0] = frame->x[0] > UINT32_MAX
            ? (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE
            : (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        return;
    }
    frame->x[0] = (uint64_t)(int64_t)process_handle_set_flags(
        scheduler_current_thread(), (neva_handle_t)frame->x[0],
        (uint32_t)frame->x[1]);
}

void trap_sys_handle_dup(TrapFrame* frame) {
    if (frame->x[0] > UINT32_MAX || frame->x[1] > UINT32_MAX
        || ((uint32_t)frame->x[1] & ~HANDLE_RIGHT_KNOWN_MASK) != 0) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        return;
    }
    frame->x[0] = process_handle_copy(
        scheduler_current_thread(), (neva_handle_t)frame->x[0],
        (uint32_t)frame->x[1]);
}
