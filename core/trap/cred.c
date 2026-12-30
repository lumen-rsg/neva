#include "trap_internal.h"
#include "credential.h"
#include "handle.h"
#include "user_access.h"

void trap_sys_setuid(TrapFrame* frame) {
    NevaThread* current = scheduler_current_thread();
    NevaThread* owner = thread_process_leader(current);
    if (!owner || frame->x[0] > UINT16_MAX) {
        frame->x[0] = (uint64_t)-1;
        return;
    }
    uint16_t new_uid = (uint16_t)frame->x[0];
    if (owner->euid == 0) {
        owner->uid = new_uid;
        owner->euid = new_uid;
        owner->suid = new_uid;
        service_process_sync_credentials(owner);
        frame->x[0] = 0;
    } else if (new_uid == owner->uid || new_uid == owner->euid
               || new_uid == owner->suid) {
        owner->euid = new_uid;
        service_process_sync_credentials(owner);
        frame->x[0] = 0;
    } else {
        frame->x[0] = (uint64_t)-1;
    }
}

void trap_sys_setgid(TrapFrame* frame) {
    NevaThread* current = scheduler_current_thread();
    NevaThread* owner = thread_process_leader(current);
    if (!owner || frame->x[0] > UINT16_MAX) {
        frame->x[0] = (uint64_t)-1;
        return;
    }
    uint16_t new_gid = (uint16_t)frame->x[0];
    if (owner->euid == 0) {
        owner->gid = new_gid;
        owner->egid = new_gid;
        owner->sgid = new_gid;
        service_process_sync_credentials(owner);
        frame->x[0] = 0;
    } else if (new_gid == owner->gid || new_gid == owner->egid
               || new_gid == owner->sgid) {
        owner->egid = new_gid;
        service_process_sync_credentials(owner);
        frame->x[0] = 0;
    } else {
        frame->x[0] = (uint64_t)-1;
    }
}

void trap_sys_seteuid(TrapFrame* frame) {
    NevaThread* current = scheduler_current_thread();
    NevaThread* owner = thread_process_leader(current);
    if (!owner || frame->x[0] > UINT16_MAX) {
        frame->x[0] = (uint64_t)-1;
        return;
    }
    uint16_t new_euid = (uint16_t)frame->x[0];
    if (owner->euid == 0 || new_euid == owner->uid || new_euid == owner->euid
        || new_euid == owner->suid) {
        owner->euid = new_euid;
        service_process_sync_credentials(owner);
        frame->x[0] = 0;
    } else {
        frame->x[0] = (uint64_t)-1;
    }
}

void trap_sys_setegid(TrapFrame* frame) {
    NevaThread* current = scheduler_current_thread();
    NevaThread* owner = thread_process_leader(current);
    if (!owner || frame->x[0] > UINT16_MAX) {
        frame->x[0] = (uint64_t)-1;
        return;
    }
    uint16_t new_egid = (uint16_t)frame->x[0];
    if (owner->euid == 0 || new_egid == owner->gid || new_egid == owner->egid
        || new_egid == owner->sgid) {
        owner->egid = new_egid;
        service_process_sync_credentials(owner);
        frame->x[0] = 0;
    } else {
        frame->x[0] = (uint64_t)-1;
    }
}

void trap_sys_getgroups(TrapFrame* frame) {
    NevaThread* current = scheduler_current_thread();
    NevaThread* owner = thread_process_leader(current);
    uint64_t max_count = frame->x[1];
    if (!owner || max_count > 64) {
        frame->x[0] = (uint64_t)-1;
        return;
    }

    int count = owner->ngroups;
    if ((uint64_t)count > max_count) count = (int)max_count;
    if (count > 0
        && copy_to_user(current->address_space, (uintptr_t)frame->x[0],
                        owner->groups, (size_t)count * sizeof(uint16_t)) < 0) {
        frame->x[0] = (uint64_t)-1;
        return;
    }
    frame->x[0] = (uint64_t)owner->ngroups;
}

void trap_sys_setgroups(TrapFrame* frame) {
    NevaThread* current = scheduler_current_thread();
    NevaThread* owner = thread_process_leader(current);
    uint64_t count = frame->x[1];
    if (!owner || owner->euid != 0 || count > 16) {
        frame->x[0] = (uint64_t)-1;
        return;
    }

    uint16_t new_groups[16] = { 0 };
    if (count > 0
        && copy_from_user(current->address_space, new_groups,
                          (uintptr_t)frame->x[0],
                          (size_t)count * sizeof(uint16_t)) < 0) {
        frame->x[0] = (uint64_t)-1;
        return;
    }
    for (uint8_t i = 0; i < 16U; i++) {
        owner->groups[i] = i < count ? new_groups[i] : 0U;
    }
    owner->ngroups = (uint8_t)count;
    service_process_sync_credentials(owner);
    frame->x[0] = 0;
}

void trap_sys_credential_mint(TrapFrame* frame) {
    NevaThread* current = scheduler_current_thread();
    if (frame->x[0] > UINT32_MAX || frame->x[1] > UINT32_MAX
        || frame->x[2] > UINT32_MAX) {
        frame->x[0] = NEVA_INVALID_HANDLE;
        return;
    }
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
    if (frame->x[0] > UINT32_MAX) {
        frame->x[0] = (uint64_t)-1;
        return;
    }
    neva_handle_t token_handle = (neva_handle_t)frame->x[0];
    NevaObject* token = process_handle_acquire_typed(
        current, token_handle, HANDLE_RIGHT_READ,
        NEVA_OBJECT_CREDENTIAL, NULL);
    if (!token) {
        frame->x[0] = (uint64_t)-1;
        return;
    }
    NevaThread* owner = thread_process_leader(current);
    int result = credential_apply(owner, token);
    object_release(token);
    if (result == 0) {
        service_process_sync_credentials(owner);
        process_handle_release(current, token_handle);
    }
    frame->x[0] = (uint64_t)result;
}
