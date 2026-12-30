#include "cap_internal.h"
#include "service.h"

static void free_caprefs(CapRef** nodes, uint32_t count) {
    for (uint32_t i = 0; i < count; i++) kfree(nodes[i]);
}

static int alloc_caprefs(CapRef** nodes, uint32_t count) {
    for (uint32_t i = 0; i < count; i++) {
        nodes[i] = (CapRef*)kmalloc(sizeof(CapRef));
        if (!nodes[i]) {
            free_caprefs(nodes, i);
            return -1;
        }
    }
    return 0;
}

static uint32_t find_free_slot_locked(const NevaThread* t) {
    for (uint32_t slot = 1; slot < t->handle_count; slot++) {
        if (!t->handles[slot].obj) return slot;
    }
    return 0;
}

static uint32_t find_spawn_caller_slot_locked(
    NevaThread* source, const SpawnHandleTransfer* transfers,
    uint16_t transfer_count) {
    uint32_t caller_slot = find_free_slot_locked(source);
    if (caller_slot != 0) return caller_slot;

    for (uint16_t i = 0; i < transfer_count; i++) {
        if (!transfers[i].move) continue;
        if (cap_entry_locked(source, transfers[i].source_handle)) {
            return cap_handle_slot(transfers[i].source_handle);
        }
    }
    return source->handle_count < PROCESS_MAX_HANDLES
        ? source->handle_count : 0;
}

static NevaStatus validate_spawn_transfers_locked(
    NevaThread* source, const SpawnHandleTransfer* transfers,
    uint16_t transfer_count) {
    for (uint16_t i = 0; i < transfer_count; i++) {
        const SpawnHandleTransfer* transfer = &transfers[i];
        HandleEntry* entry = cap_entry_locked(source, transfer->source_handle);
        if (!entry || entry->obj != transfer->pinned_object
            || transfer->requested_rights == 0
            || (transfer->requested_rights & ~entry->rights) != 0
            || (entry->rights & HANDLE_RIGHT_TRANSFER) == 0
            || entry->flags != transfer->handle_flags) {
            return entry ? NEVA_STATUS_ACCESS_DENIED : NEVA_STATUS_STALE;
        }
        for (uint16_t prev = 0; prev < i; prev++) {
            if (transfers[prev].source_handle == transfer->source_handle
                && (transfers[prev].move || transfer->move)) {
                return NEVA_STATUS_INVALID_ARGUMENT;
            }
        }
    }
    return NEVA_STATUS_OK;
}

static neva_handle_t publish_handle_node_locked(
    NevaThread* holder, uint32_t slot, NevaObject* obj, CapRef* ref,
    uint32_t rights, uint32_t flags, uint8_t accounted) {
    HandleEntry* entry = &holder->handles[slot];
    capref_insert_node_locked(obj, ref, holder, slot, rights);
    entry->obj = obj;
    entry->rights = rights;
    entry->flags = flags;
    entry->domain_accounted = accounted;
    return cap_handle_encode(slot, entry->generation);
}

static uint32_t publish_spawn_transfers_locked(
    NevaThread* source, NevaThread* destination,
    const SpawnHandleTransfer* transfers, uint16_t transfer_count,
    CapRef* const* prepared, uint32_t* node_index,
    neva_handle_t* child_handles) {
    uint32_t moved_accounted = 0;
    for (uint16_t i = 0; i < transfer_count; i++) {
        const SpawnHandleTransfer* transfer = &transfers[i];
        uint32_t source_slot = cap_handle_slot(transfer->source_handle);
        HandleEntry* source_entry = &source->handles[source_slot];
        uint32_t destination_slot = destination->handle_count++;
        CapRef* ref = NULL;

        if (transfer->move) {
            if (!source_entry->obj) continue;
            ref = capref_detach_locked(source_entry->obj, source, source_slot);
            moved_accounted += source_entry->domain_accounted;
            cap_clear_entry_locked(source_entry);
        } else {
            ref = prepared[(*node_index)++];
            transfer->pinned_object->ref_count++;
        }

        child_handles[i + 2U] = publish_handle_node_locked(
            destination, destination_slot, transfer->pinned_object, ref,
            transfer->requested_rights, transfer->handle_flags, 0);
    }
    return moved_accounted;
}

static void publish_spawn_intrinsic_handles_locked(
    NevaThread* destination, NevaObject* process_object,
    NevaObject* domain_object, CapRef* const* prepared, uint32_t* node_index,
    neva_handle_t* child_handles) {
    NevaObject* intrinsic[2] = { process_object, domain_object };
    const uint32_t intrinsic_rights = HANDLE_RIGHT_RPC | HANDLE_RIGHT_SIGNAL
        | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_ADMIN;
    for (uint32_t i = 0; i < 2; i++) {
        uint32_t slot = destination->handle_count++;
        intrinsic[i]->ref_count++;
        child_handles[i] = publish_handle_node_locked(
            destination, slot, intrinsic[i], prepared[(*node_index)++],
            intrinsic_rights, 0, 0);
    }
}

NevaStatus process_handle_commit_spawn(
    NevaThread* source, NevaThread* destination, NevaObject* process_object,
    NevaObject* domain_object, const SpawnHandleTransfer* transfers,
    uint16_t transfer_count, neva_handle_t* child_handles,
    neva_handle_t* caller_process_handle) {
    source = cap_owner(source);
    if (!source || !destination || !destination->handles || !process_object
        || !domain_object || !child_handles || !caller_process_handle
        || transfer_count > NEVA_SPAWN_MAX_HANDLES
        || (transfer_count > 0 && !transfers)
        || (uint32_t)transfer_count + 3U > PROCESS_MAX_HANDLES) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }

    int account_caller = source->service_domain != NULL;
    if (account_caller
        && cap_reserve_domain_handles(source, 1) != NEVA_STATUS_OK) {
        return NEVA_STATUS_QUOTA_EXCEEDED;
    }

    // COPY entries, the two intrinsic child handles, and the caller result each
    // need a tracking node. MOVE entries reuse their exact source CapRef.
    CapRef* prepared[NEVA_SPAWN_MAX_HANDLES + 3] = { 0 };
    uint32_t needed = 3;
    for (uint16_t i = 0; i < transfer_count; i++) {
        if (!transfers[i].move) needed++;
    }
    if (alloc_caprefs(prepared, needed) < 0) {
        if (account_caller) cap_release_domain_handles(source, 1);
        return NEVA_STATUS_NO_MEMORY;
    }

    uint64_t irq_state = cap_lock();
    if (destination->handle_count != 1) {
        cap_unlock(irq_state);
        free_caprefs(prepared, needed);
        if (account_caller) cap_release_domain_handles(source, 1);
        return NEVA_STATUS_BAD_STATE;
    }

    uint32_t caller_slot = find_spawn_caller_slot_locked(
        source, transfers, transfer_count);
    if (caller_slot == 0) {
        cap_unlock(irq_state);
        free_caprefs(prepared, needed);
        if (account_caller) cap_release_domain_handles(source, 1);
        return NEVA_STATUS_LIMIT_REACHED;
    }

    NevaStatus validation = validate_spawn_transfers_locked(
        source, transfers, transfer_count);
    if (validation != NEVA_STATUS_OK) {
        cap_unlock(irq_state);
        free_caprefs(prepared, needed);
        if (account_caller) cap_release_domain_handles(source, 1);
        return validation;
    }

    uint32_t node_index = 0;
    uint32_t moved_accounted = publish_spawn_transfers_locked(
        source, destination, transfers, transfer_count, prepared, &node_index,
        child_handles);
    publish_spawn_intrinsic_handles_locked(
        destination, process_object, domain_object, prepared, &node_index,
        child_handles);

    if (caller_slot == source->handle_count) source->handle_count++;
    uint32_t caller_rights = HANDLE_RIGHT_RPC | HANDLE_RIGHT_SIGNAL
        | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_ADMIN | HANDLE_RIGHT_TRANSFER;
    process_object->ref_count++;
    *caller_process_handle = publish_handle_node_locked(
        source, caller_slot, process_object, prepared[node_index++],
        caller_rights, 0, (uint8_t)account_caller);
    cap_unlock(irq_state);

    if (moved_accounted) cap_release_domain_handles(source, moved_accounted);
    return node_index == needed ? NEVA_STATUS_OK : NEVA_STATUS_BAD_STATE;
}

NevaStatus process_handle_commit_fork(
    NevaThread* parent, NevaThread* child, neva_handle_t child_intrinsic_handle,
    NevaObject* expected_parent_process, NevaObject* child_process,
    neva_handle_t* parent_process_handle) {
    parent = cap_owner(parent);
    if (!parent || !child || !expected_parent_process || !child_process
        || !parent_process_handle) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    int account_parent = parent->service_domain != NULL;
    if (account_parent
        && cap_reserve_domain_handles(parent, 1) != NEVA_STATUS_OK) {
        return NEVA_STATUS_QUOTA_EXCEEDED;
    }
    CapRef* parent_ref = (CapRef*)kmalloc(sizeof(*parent_ref));
    if (!parent_ref) {
        if (account_parent) cap_release_domain_handles(parent, 1);
        return NEVA_STATUS_NO_MEMORY;
    }

    uint64_t irq_state = cap_lock();
    HandleEntry* child_entry = cap_entry_locked(child, child_intrinsic_handle);
    uint32_t parent_slot = find_free_slot_locked(parent);
    if (!parent_slot && parent->handle_count < PROCESS_MAX_HANDLES) {
        parent_slot = parent->handle_count;
    }
    if (!child_entry || child_entry->obj != expected_parent_process
        || parent_slot == 0) {
        cap_unlock(irq_state);
        kfree(parent_ref);
        if (account_parent) cap_release_domain_handles(parent, 1);
        return child_entry ? NEVA_STATUS_LIMIT_REACHED : NEVA_STATUS_STALE;
    }

    uint32_t child_slot = cap_handle_slot(child_intrinsic_handle);
    CapRef* intrinsic_ref = capref_detach_locked(
        expected_parent_process, child, child_slot);
    if (!intrinsic_ref) {
        cap_unlock(irq_state);
        kfree(parent_ref);
        if (account_parent) cap_release_domain_handles(parent, 1);
        return NEVA_STATUS_BAD_STATE;
    }
    expected_parent_process->ref_count--;
    child_process->ref_count++;
    capref_insert_node_locked(child_process, intrinsic_ref, child, child_slot,
                              child_entry->rights);
    child_entry->obj = child_process;

    if (parent_slot == parent->handle_count) parent->handle_count++;
    uint32_t rights = HANDLE_RIGHT_RPC | HANDLE_RIGHT_SIGNAL
        | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_ADMIN | HANDLE_RIGHT_TRANSFER;
    child_process->ref_count++;
    *parent_process_handle = publish_handle_node_locked(
        parent, parent_slot, child_process, parent_ref, rights, 0,
        (uint8_t)account_parent);
    cap_unlock(irq_state);
    return NEVA_STATUS_OK;
}
