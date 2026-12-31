#include "process_authority.h"

#include "thread.h"

#include <stddef.h>
#include <stdint.h>

int process_may_signal(const NevaThread* caller, const NevaThread* target) {
    // UID authority applies to EL0 processes, never to kernel continuations
    // that own device work independently of a service lifetime.
    if (!caller || !target || !target->address_space) return 0;
    const NevaThread* caller_owner = thread_process_leader_const(caller);
    const NevaThread* target_owner = thread_process_leader_const(target);
    if (caller == target || caller_owner->id == target_owner->id) return 1;
    NevaCredSnapshot caller_cred = thread_cred_snapshot(caller_owner);
    if (caller_cred.euid == 0U) return 1;
    NevaCredSnapshot target_cred = thread_cred_snapshot(target_owner);
    return caller_cred.euid == target_cred.uid
        || caller_cred.euid == target_cred.euid
        || caller_cred.euid == target_cred.suid;
}

int process_may_inspect(const NevaThread* caller, const NevaThread* target) {
    if (!caller || !target) return 0;
    NevaCredSnapshot caller_cred = thread_cred_snapshot(caller);
    if (caller_cred.euid == 0U) return 1;
    NevaCredSnapshot target_cred = thread_cred_snapshot(target);
    return caller_cred.euid == target_cred.euid;
}

int process_may_register_name(const NevaThread* caller, const char* name) {
    if (!caller || !name) return 0;
    NevaCredSnapshot caller_cred = thread_cred_snapshot(caller);
    if (caller_cred.euid == 0U) return 1;

    const char prefix[] = "user.";
    for (size_t i = 0; i < sizeof(prefix) - 1; i++) {
        if (name[i] != prefix[i]) return 0;
    }

    uint32_t uid = 0;
    size_t position = sizeof(prefix) - 1;
    int digits = 0;
    while (name[position] >= '0' && name[position] <= '9') {
        uid = uid * 10U + (uint32_t)(name[position] - '0');
        if (uid > UINT16_MAX) return 0;
        position++;
        digits++;
    }
    return digits > 0 && name[position] == '.' && uid == caller_cred.euid;
}
