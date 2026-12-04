#include "trap_internal.h"
#include "credential.h"
#include "handle.h"
#include "user_access.h"

void trap_sys_setuid(TrapFrame* frame) {
    NevaThread* current = scheduler_current_thread();
    uint16_t new_uid = (uint16_t)frame->x[0];
    if (new_uid == current->uid || new_uid == current->euid
        || new_uid == current->suid) {
        current->euid = new_uid;
        frame->x[0] = 0;
    } else {
        frame->x[0] = (uint64_t)-1;
    }
}

void trap_sys_setgid(TrapFrame* frame) {
    NevaThread* current = scheduler_current_thread();
    uint16_t new_gid = (uint16_t)frame->x[0];
    if (new_gid == current->gid || new_gid == current->egid
        || new_gid == current->sgid) {
        current->egid = new_gid;
        frame->x[0] = 0;
    } else {
        frame->x[0] = (uint64_t)-1;
    }
}

void trap_sys_seteuid(TrapFrame* frame) {
    NevaThread* current = scheduler_current_thread();
    uint16_t new_euid = (uint16_t)frame->x[0];
    if (new_euid == current->uid || new_euid == current->euid
        || new_euid == current->suid) {
        current->euid = new_euid;
        frame->x[0] = 0;
    } else {
        frame->x[0] = (uint64_t)-1;
    }
}

void trap_sys_setegid(TrapFrame* frame) {
    NevaThread* current = scheduler_current_thread();
    uint16_t new_egid = (uint16_t)frame->x[0];
    if (new_egid == current->gid || new_egid == current->egid
        || new_egid == current->sgid) {
        current->egid = new_egid;
        frame->x[0] = 0;
    } else {
        frame->x[0] = (uint64_t)-1;
    }
}

void trap_sys_getgroups(TrapFrame* frame) {
    NevaThread* current = scheduler_current_thread();
    uint64_t max_count = frame->x[1];
    if (max_count > 16) {
        frame->x[0] = (uint64_t)-1;
        return;
    }

    int count = current->ngroups;
    if ((uint64_t)count > max_count) count = (int)max_count;
    if (count > 0
        && copy_to_user(current->address_space, (uintptr_t)frame->x[0],
                        current->groups, (size_t)count * sizeof(uint16_t)) < 0) {
        frame->x[0] = (uint64_t)-1;
        return;
    }
    frame->x[0] = (uint64_t)current->ngroups;
}

void trap_sys_credential_mint(TrapFrame* frame) {
    NevaThread* current = scheduler_current_thread();
    NevaObject* authority = process_handle_acquire_typed(
        current, (neva_handle_t)frame->x[0], HANDLE_RIGHT_WRITE,
        NEVA_OBJECT_CREDENTIAL_AUTHORITY, NULL);
    if (!authority) {
        frame->x[0] = NEVA_INVALID_HANDLE;
        return;
    }
    object_release(authority);

    uint32_t target_pid = (uint32_t)frame->x[1];
    NevaThread* target = scheduler_find_by_pid(target_pid);
    if (!target) {
        frame->x[0] = NEVA_INVALID_HANDLE;
        return;
    }
    scheduler_thread_release(target);

    uint64_t packed = frame->x[2];
    NevaObject* token = credential_mint(
        target_pid, (uint16_t)(packed >> 16), (uint16_t)packed);
    if (!token) {
        frame->x[0] = NEVA_INVALID_HANDLE;
        return;
    }
    neva_handle_t handle = process_handle_register(
        current, token, HANDLE_RIGHT_READ | HANDLE_RIGHT_TRANSFER);
    if (handle == NEVA_INVALID_HANDLE) token->vtable->destroy(token);
    frame->x[0] = handle;
}

void trap_sys_credential_apply(TrapFrame* frame) {
    NevaThread* current = scheduler_current_thread();
    neva_handle_t token_handle = (neva_handle_t)frame->x[0];
    NevaObject* token = process_handle_acquire_typed(
        current, token_handle, HANDLE_RIGHT_READ,
        NEVA_OBJECT_CREDENTIAL, NULL);
    if (!token) {
        frame->x[0] = (uint64_t)-1;
        return;
    }
    int result = credential_apply(current, token);
    object_release(token);
    if (result == 0) process_handle_release(current, token_handle);
    frame->x[0] = (uint64_t)result;
}
