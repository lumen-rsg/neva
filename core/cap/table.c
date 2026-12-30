#include "cap_internal.h"
#include "shm.h"

HandleEntry* cap_entry_locked(NevaThread* t, neva_handle_t handle) {
    t = cap_owner(t);
    if (!t || !t->handles || handle == NEVA_INVALID_HANDLE) return NULL;

    uint32_t slot = cap_handle_slot(handle);
    if (slot == 0 || slot >= t->handle_count) return NULL;

    HandleEntry* entry = &t->handles[slot];
    if (!entry->obj || entry->generation != cap_handle_generation(handle)) {
        return NULL;
    }
    return entry;
}

neva_handle_t cap_process_register_locked(NevaThread* t, NevaObject* obj,
                                          uint32_t rights) {
    t = cap_owner(t);
    if (!t || (!t->handles && !t->address_space)) {
        return cap_global_register_locked(obj);
    }
    if (!t->handles) return NEVA_INVALID_HANDLE;

    uint32_t slot = 0;
    for (uint32_t i = 1; i < t->handle_count; i++) {
        if (t->handles[i].obj == NULL) {
            slot = i;
            break;
        }
    }
    if (slot == 0) {
        if (t->handle_count >= PROCESS_MAX_HANDLES) return NEVA_INVALID_HANDLE;
        slot = t->handle_count;
    }

    if (capref_insert_locked(obj, t, slot, rights) < 0) {
        return NEVA_INVALID_HANDLE;
    }
    if (slot == t->handle_count) t->handle_count++;

    t->handles[slot].obj = obj;
    t->handles[slot].rights = rights;
    t->handles[slot].flags = 0;
    t->handles[slot].domain_accounted = 0;
    obj->ref_count++;
    return cap_handle_encode(slot, t->handles[slot].generation);
}

int handle_table_init(NevaThread* t) {
    if (!t) return -1;
    HandleEntry* handles = (HandleEntry*)kmalloc(
        PROCESS_MAX_HANDLES * sizeof(HandleEntry));
    if (!handles) return -1;

    for (int i = 0; i < PROCESS_MAX_HANDLES; i++) {
        handles[i].obj = NULL;
        handles[i].rights = 0;
        handles[i].flags = 0;
        handles[i].generation = 0;
        handles[i].domain_accounted = 0;
    }
    uint64_t irq_state = cap_lock();
    t->handles = handles;
    t->handle_count = 1; // Slot 0 is reserved (invalid)
    cap_unlock(irq_state);
    return 0;
}

neva_handle_t process_handle_register(NevaThread* t, NevaObject* obj,
                                      uint32_t rights) {
    if (!obj) return NEVA_INVALID_HANDLE;
    t = cap_owner(t);
    int account = t && t->handles && t->service_domain;
    if (account && cap_reserve_domain_handles(t, 1) != NEVA_STATUS_OK) {
        return NEVA_INVALID_HANDLE;
    }
    uint64_t irq_state = cap_lock();
    neva_handle_t handle = cap_process_register_locked(t, obj, rights);
    if (handle != NEVA_INVALID_HANDLE && account) {
        HandleEntry* entry = cap_entry_locked(t, handle);
        if (entry) entry->domain_accounted = 1;
    }
    cap_unlock(irq_state);
    if (handle == NEVA_INVALID_HANDLE && account) {
        cap_release_domain_handles(t, 1);
    }
    return handle;
}

NevaObject* process_handle_acquire(NevaThread* t, neva_handle_t handle,
                                   uint32_t required_rights,
                                   uint32_t* rights_out) {
    t = cap_owner(t);
    uint64_t irq_state = cap_lock();
    NevaObject* obj = NULL;
    uint32_t rights = HANDLE_RIGHT_ALL;
    if (!t || (!t->handles && !t->address_space)) {
        obj = cap_global_lookup_locked(handle);
    } else if (t->handles) {
        HandleEntry* entry = cap_entry_locked(t, handle);
        if (entry && (entry->rights & required_rights) == required_rights) {
            obj = entry->obj;
            rights = entry->rights;
        }
    }
    if (obj) obj->ref_count++;
    if (obj && rights_out) *rights_out = rights;
    cap_unlock(irq_state);
    return obj;
}

NevaObject* process_handle_acquire_typed(NevaThread* t, neva_handle_t handle,
                                         uint32_t required_rights,
                                         NevaObjectType expected_type,
                                         uint32_t* rights_out) {
    NevaObject* obj = process_handle_acquire(t, handle, required_rights,
                                             rights_out);
    if (obj && obj->type != expected_type) {
        object_release(obj);
        return NULL;
    }
    return obj;
}

NevaObject* process_handle_acquire_rpc(NevaThread* t, neva_handle_t handle,
                                       uint32_t method,
                                       uint32_t* rights_out) {
    uint64_t irq_state = cap_lock();
    HandleEntry* entry = cap_entry_locked(t, handle);
    NevaObject* obj = NULL;
    if (entry) {
        uint32_t required = HANDLE_RIGHT_RPC
            | cap_rpc_method_rights(entry->obj->type, method);
        // Attenuated SHM handles transferred for I/O historically omit
        // HANDLE_RIGHT_RPC (SHM was syscall-only prior to SHM_RPC_QUERY).
        // Allow non-mutating SHM_RPC_QUERY on any readable SHM capability.
        if (entry->obj->type == NEVA_OBJECT_SHM && method == SHM_RPC_QUERY) {
            required = cap_rpc_method_rights(entry->obj->type, method);
        }
        if ((entry->rights & required) == required) {
            obj = entry->obj;
            obj->ref_count++;
            if (rights_out) *rights_out = entry->rights;
        }
    }
    cap_unlock(irq_state);
    return obj;
}

int process_handle_get_rights(NevaThread* t, neva_handle_t handle,
                              uint32_t* rights_out) {
    if (!rights_out) return -1;
    uint64_t irq_state = cap_lock();
    HandleEntry* entry = cap_entry_locked(t, handle);
    int result = -1;
    if (entry) {
        *rights_out = entry->rights;
        result = 0;
    }
    cap_unlock(irq_state);
    return result;
}

NevaStatus process_handle_get_flags(NevaThread* t, neva_handle_t handle,
                                    uint32_t* flags_out) {
    if (!flags_out) return NEVA_STATUS_INVALID_ARGUMENT;

    uint64_t irq_state = cap_lock();
    HandleEntry* entry = cap_entry_locked(t, handle);
    if (!entry) {
        cap_unlock(irq_state);
        return NEVA_STATUS_BAD_HANDLE;
    }
    *flags_out = entry->flags;
    cap_unlock(irq_state);
    return NEVA_STATUS_OK;
}

NevaStatus process_handle_set_flags(NevaThread* t, neva_handle_t handle,
                                    uint32_t flags) {
    if ((flags & ~HANDLE_FLAGS_MASK) != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }

    uint64_t irq_state = cap_lock();
    HandleEntry* entry = cap_entry_locked(t, handle);
    if (!entry) {
        cap_unlock(irq_state);
        return NEVA_STATUS_BAD_HANDLE;
    }
    entry->flags = flags;
    cap_unlock(irq_state);
    return NEVA_STATUS_OK;
}

int process_handle_attenuate(NevaThread* t, neva_handle_t handle,
                             uint32_t requested_rights) {
    t = cap_owner(t);
    uint64_t irq_state = cap_lock();
    HandleEntry* entry = cap_entry_locked(t, handle);
    if (!entry) {
        cap_unlock(irq_state);
        return -1;
    }

    uint32_t slot = cap_handle_slot(handle);
    entry->rights &= requested_rights;
    for (CapRef* ref = entry->obj->cap_refs; ref; ref = ref->next) {
        if (ref->holder == t && ref->slot == slot) {
            ref->rights = entry->rights;
            cap_unlock(irq_state);
            return 0;
        }
    }
    cap_unlock(irq_state);
    return -1;
}

neva_handle_t process_handle_copy(NevaThread* t, neva_handle_t src,
                                  uint32_t attenuated_rights) {
    t = cap_owner(t);
    int account = t && t->handles && t->service_domain;
    if (account && cap_reserve_domain_handles(t, 1) != NEVA_STATUS_OK) {
        return NEVA_INVALID_HANDLE;
    }
    uint64_t irq_state = cap_lock();
    HandleEntry* entry = cap_entry_locked(t, src);
    if (!entry) {
        cap_unlock(irq_state);
        if (account) cap_release_domain_handles(t, 1);
        return NEVA_INVALID_HANDLE;
    }
    // Attenuate: can only reduce rights, never add new ones.
    uint32_t new_rights = entry->rights & attenuated_rights;
    neva_handle_t handle = cap_process_register_locked(t, entry->obj,
                                                       new_rights);
    if (handle != NEVA_INVALID_HANDLE && account) {
        HandleEntry* destination = cap_entry_locked(t, handle);
        if (destination) destination->domain_accounted = 1;
    }
    cap_unlock(irq_state);
    if (handle == NEVA_INVALID_HANDLE && account) {
        cap_release_domain_handles(t, 1);
    }
    return handle;
}

neva_handle_t process_handle_transfer(NevaThread* source,
                                      NevaThread* destination,
                                      neva_handle_t source_handle,
                                      uint32_t requested_rights) {
    source = cap_owner(source);
    destination = cap_owner(destination);
    if (!source || !destination) return NEVA_INVALID_HANDLE;
    int account = destination->handles && destination->service_domain;
    if (account
        && cap_reserve_domain_handles(destination, 1) != NEVA_STATUS_OK) {
        return NEVA_INVALID_HANDLE;
    }
    uint64_t irq_state = cap_lock();
    HandleEntry* entry = cap_entry_locked(source, source_handle);
    if (!entry || (entry->rights & HANDLE_RIGHT_TRANSFER) == 0) {
        cap_unlock(irq_state);
        if (account) cap_release_domain_handles(destination, 1);
        return NEVA_INVALID_HANDLE;
    }

    uint32_t transferred_rights = entry->rights & requested_rights;
    neva_handle_t handle = cap_process_register_locked(
        destination, entry->obj, transferred_rights);
    if (handle != NEVA_INVALID_HANDLE && account) {
        HandleEntry* destination_entry = cap_entry_locked(destination, handle);
        if (destination_entry) destination_entry->domain_accounted = 1;
    }
    cap_unlock(irq_state);
    if (handle == NEVA_INVALID_HANDLE && account) {
        cap_release_domain_handles(destination, 1);
    }
    return handle;
}
