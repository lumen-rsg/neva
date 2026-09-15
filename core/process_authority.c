#include "process_authority.h"

#include "thread.h"

#include <stddef.h>
#include <stdint.h>

int process_may_signal(const NevaThread* caller, const NevaThread* target) {
    // UID authority applies to EL0 processes, never to kernel continuations
    // that own device work independently of a service lifetime.
    if (!caller || !target || !target->address_space) return 0;
    return caller->id == target->id || caller->euid == 0
        || caller->euid == target->uid || caller->euid == target->euid
        || caller->euid == target->suid;
}

int process_may_inspect(const NevaThread* caller, const NevaThread* target) {
    if (!caller || !target) return 0;
    return caller->euid == 0 || caller->euid == target->euid;
}

int process_may_register_name(const NevaThread* caller, const char* name) {
    if (!caller || !name) return 0;
    if (caller->euid == 0) return 1;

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
    return digits > 0 && name[position] == '.' && uid == caller->euid;
}
