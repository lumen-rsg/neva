#include "cap_internal.h"
#include "service.h"

#ifdef NEVA_HOST_TEST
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
#endif

static uint32_t find_spawn_caller_slot_locked(
    NevaThread* source, ProcessHandleTable* source_table,
    const SpawnHandleTransfer* transfers, uint16_t transfer_count) {
    uint32_t caller_slot = cap_bitmap_find_free_locked(source_table);
    if (caller_slot != 0U) return caller_slot;

    for (uint16_t i = 0; i < transfer_count; i++) {
        if (!transfers[i].move) continue;
        if (cap_entry_locked(source, source_table, transfers[i].source_handle)) {
            return cap_handle_slot(transfers[i].source_handle);
        }
    }
    return 0U;
}

static NevaStatus validate_spawn_transfers_locked(
    NevaThread* source, ProcessHandleTable* source_table,
    const SpawnHandleTransfer* transfers, uint16_t transfer_count) {
    for (uint16_t i = 0; i < transfer_count; i++) {
        const SpawnHandleTransfer* transfer = &transfers[i];
        HandleEntry* entry = cap_entry_locked(
            source, source_table, transfer->source_handle);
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
    NevaThread* holder, ProcessHandleTable* table, uint32_t slot,
    NevaObject* obj, CapRef* host_node, uint32_t rights, uint32_t flags,
    uint8_t accounted) {
    HandleEntry* entry = &table->entries[slot];
    capref_link_locked(obj, holder, slot, entry, host_node);
    cap_bitmap_mark_used_locked(table, slot);
    entry->rights = rights;
    entry->flags = flags;
    entry->domain_accounted = accounted;
    __atomic_store_n(&entry->obj, obj, __ATOMIC_RELEASE);
    return cap_handle_encode(slot, entry->generation);
}

static uint32_t publish_spawn_transfers_locked(
    ProcessHandleTable* src_table,
    NevaThread* destination, ProcessHandleTable* dst_table,
    const SpawnHandleTransfer* transfers, uint16_t transfer_count,
    CapRef* const* prepared, uint32_t* node_index,
    neva_handle_t* child_handles) {
    uint32_t moved_accounted = 0;
    for (uint16_t i = 0; i < transfer_count; i++) {
        const SpawnHandleTransfer* transfer = &transfers[i];
        uint32_t source_slot = cap_handle_slot(transfer->source_handle);
        HandleEntry* source_entry = &src_table->entries[source_slot];
        uint32_t destination_slot = destination->handle_count++;
        HandleEntry* dst_entry = &dst_table->entries[destination_slot];

        if (transfer->move) {
            if (!source_entry->obj) continue;
            moved_accounted += source_entry->domain_accounted;
            capref_move_locked(transfer->pinned_object, source_entry,
                               destination, destination_slot, dst_entry);
            cap_clear_entry_locked(src_table, source_slot);
            cap_bitmap_mark_used_locked(dst_table, destination_slot);
            dst_entry->rights = transfer->requested_rights;
            dst_entry->flags = transfer->handle_flags;
            dst_entry->domain_accounted = 0;
            __atomic_store_n(&dst_entry->obj, transfer->pinned_object,
                             __ATOMIC_RELEASE);
            child_handles[i + 2U] = cap_handle_encode(
                destination_slot, dst_entry->generation);
        } else {
            CapRef* node = prepared ? prepared[(*node_index)++] : NULL;
            cap_object_inc_ref(transfer->pinned_object);
            child_handles[i + 2U] = publish_handle_node_locked(
                destination, dst_table, destination_slot,
                transfer->pinned_object, node, transfer->requested_rights,
                transfer->handle_flags, 0);
        }
    }
    return moved_accounted;
}

static void publish_spawn_intrinsic_handles_locked(
    NevaThread* destination, ProcessHandleTable* dst_table,
    NevaObject* process_object, NevaObject* domain_object,
    CapRef* const* prepared, uint32_t* node_index,
    neva_handle_t* child_handles) {
    NevaObject* intrinsic[2] = { process_object, domain_object };
    const uint32_t intrinsic_rights = HANDLE_RIGHT_RPC | HANDLE_RIGHT_SIGNAL
        | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_ADMIN;
    for (uint32_t i = 0; i < 2; i++) {
        uint32_t slot = destination->handle_count++;
        cap_object_inc_ref(intrinsic[i]);
        CapRef* node = prepared ? prepared[(*node_index)++] : NULL;
        child_handles[i] = publish_handle_node_locked(
            destination, dst_table, slot, intrinsic[i], node,
            intrinsic_rights, 0, 0);
    }
}

NevaStatus process_handle_commit_spawn(
    NevaThread* source, NevaThread* destination, NevaObject* process_object,
    NevaObject* domain_object, const SpawnHandleTransfer* transfers,
    uint16_t transfer_count, neva_handle_t* child_handles,
    neva_handle_t* caller_process_handle) {
    source = cap_owner(source);
    if (!source || !destination || !process_object || !domain_object
        || !child_handles || !caller_process_handle
        || transfer_count > NEVA_SPAWN_MAX_HANDLES
        || (transfer_count > 0 && !transfers)
        || (uint32_t)transfer_count + 3U > PROCESS_MAX_HANDLES) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    ProcessHandleTable* src_table = cap_table_pin(source);
    ProcessHandleTable* dst_table = cap_table_pin(destination);
    if (!src_table || !dst_table) {
        cap_table_release(src_table);
        cap_table_release(dst_table);
        return NEVA_STATUS_INVALID_ARGUMENT;
    }

    int account_caller = source->service_domain != NULL;
    if (account_caller
        && cap_reserve_domain_handles(source, 1) != NEVA_STATUS_OK) {
        cap_table_release(src_table);
        cap_table_release(dst_table);
        return NEVA_STATUS_QUOTA_EXCEEDED;
    }

#ifdef NEVA_HOST_TEST
    // COPY entries, the two intrinsic child handles, and the caller result each
    // need a tracking node. MOVE entries reuse their exact source CapRef.
    CapRef* prepared[NEVA_SPAWN_MAX_HANDLES + 3] = { 0 };
    uint32_t needed = 3;
    for (uint16_t i = 0; i < transfer_count; i++) {
        if (!transfers[i].move) needed++;
    }
    if (alloc_caprefs(prepared, needed) < 0) {
        if (account_caller) cap_release_domain_handles(source, 1);
        cap_table_release(src_table);
        cap_table_release(dst_table);
        return NEVA_STATUS_NO_MEMORY;
    }
#else
    CapRef* const* prepared = NULL;
#endif

    uint64_t irq_state = cap_tables_lock_two(src_table, dst_table);
    if (!cap_table_attached_locked(source, src_table)
        || !cap_table_attached_locked(destination, dst_table)
        || destination->handle_count != 1U) {
        cap_tables_unlock_two(src_table, dst_table, irq_state);
#ifdef NEVA_HOST_TEST
        free_caprefs(prepared, needed);
#endif
        if (account_caller) cap_release_domain_handles(source, 1);
        cap_table_release(src_table);
        cap_table_release(dst_table);
        return NEVA_STATUS_BAD_STATE;
    }

    uint32_t caller_slot = find_spawn_caller_slot_locked(
        source, src_table, transfers, transfer_count);
    if (caller_slot == 0U) {
        cap_tables_unlock_two(src_table, dst_table, irq_state);
#ifdef NEVA_HOST_TEST
        free_caprefs(prepared, needed);
#endif
        if (account_caller) cap_release_domain_handles(source, 1);
        cap_table_release(src_table);
        cap_table_release(dst_table);
        return NEVA_STATUS_LIMIT_REACHED;
    }

    NevaStatus validation = validate_spawn_transfers_locked(
        source, src_table, transfers, transfer_count);
    if (validation != NEVA_STATUS_OK) {
        cap_tables_unlock_two(src_table, dst_table, irq_state);
#ifdef NEVA_HOST_TEST
        free_caprefs(prepared, needed);
#endif
        if (account_caller) cap_release_domain_handles(source, 1);
        cap_table_release(src_table);
        cap_table_release(dst_table);
        return validation;
    }

    uint32_t node_index = 0;
    uint32_t moved_accounted = publish_spawn_transfers_locked(
        src_table, destination, dst_table, transfers, transfer_count,
        prepared, &node_index, child_handles);
    publish_spawn_intrinsic_handles_locked(
        destination, dst_table, process_object, domain_object, prepared,
        &node_index, child_handles);

    if (caller_slot >= source->handle_count) {
        source->handle_count = caller_slot + 1U;
    }
    uint32_t caller_rights = HANDLE_RIGHT_RPC | HANDLE_RIGHT_SIGNAL
        | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_ADMIN | HANDLE_RIGHT_TRANSFER;
    cap_object_inc_ref(process_object);
#ifdef NEVA_HOST_TEST
    CapRef* caller_node = prepared[node_index++];
#else
    CapRef* caller_node = NULL;
#endif
    *caller_process_handle = publish_handle_node_locked(
        source, src_table, caller_slot, process_object, caller_node,
        caller_rights, 0, (uint8_t)account_caller);
    cap_tables_unlock_two(src_table, dst_table, irq_state);

    if (moved_accounted) cap_release_domain_handles(source, moved_accounted);
    cap_table_release(src_table);
    cap_table_release(dst_table);
#ifdef NEVA_HOST_TEST
    return node_index == needed ? NEVA_STATUS_OK : NEVA_STATUS_BAD_STATE;
#else
    return NEVA_STATUS_OK;
#endif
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
    ProcessHandleTable* parent_table = cap_table_pin(parent);
    ProcessHandleTable* child_table = cap_table_pin(child);
    if (!parent_table || !child_table) {
        cap_table_release(parent_table);
        cap_table_release(child_table);
        return NEVA_STATUS_INVALID_ARGUMENT;
    }

    int account_parent = parent->service_domain != NULL;
    if (account_parent
        && cap_reserve_domain_handles(parent, 1) != NEVA_STATUS_OK) {
        cap_table_release(parent_table);
        cap_table_release(child_table);
        return NEVA_STATUS_QUOTA_EXCEEDED;
    }
    CapRef* parent_ref = NULL;
#ifdef NEVA_HOST_TEST
    parent_ref = (CapRef*)kmalloc(sizeof(*parent_ref));
    if (!parent_ref) {
        if (account_parent) cap_release_domain_handles(parent, 1);
        cap_table_release(parent_table);
        cap_table_release(child_table);
        return NEVA_STATUS_NO_MEMORY;
    }
#endif

    NevaObject* destroy_old = NULL;
    uint64_t irq_state = cap_tables_lock_two(parent_table, child_table);
    HandleEntry* child_entry = cap_entry_locked(
        child, child_table, child_intrinsic_handle);
    uint32_t parent_slot = cap_table_attached_locked(parent, parent_table)
        ? cap_bitmap_find_free_locked(parent_table) : 0U;
    if (!child_entry || child_entry->obj != expected_parent_process
        || parent_slot == 0U) {
        cap_tables_unlock_two(parent_table, child_table, irq_state);
#ifdef NEVA_HOST_TEST
        kfree(parent_ref);
#endif
        if (account_parent) cap_release_domain_handles(parent, 1);
        cap_table_release(parent_table);
        cap_table_release(child_table);
        return child_entry ? NEVA_STATUS_LIMIT_REACHED : NEVA_STATUS_STALE;
    }

    uint32_t child_slot = cap_handle_slot(child_intrinsic_handle);
    CapRef* old_ref = capref_unlink_locked(expected_parent_process, child_entry);
#ifdef NEVA_HOST_TEST
    if (!old_ref) {
        cap_tables_unlock_two(parent_table, child_table, irq_state);
        kfree(parent_ref);
        if (account_parent) cap_release_domain_handles(parent, 1);
        cap_table_release(parent_table);
        cap_table_release(child_table);
        return NEVA_STATUS_BAD_STATE;
    }
#endif
    destroy_old = cap_object_drop_atomic(expected_parent_process);
    cap_object_inc_ref(child_process);
    capref_link_locked(child_process, child, child_slot, child_entry, old_ref);
    __atomic_store_n(&child_entry->obj, child_process, __ATOMIC_RELEASE);

    if (parent_slot >= parent->handle_count) {
        parent->handle_count = parent_slot + 1U;
    }
    uint32_t rights = HANDLE_RIGHT_RPC | HANDLE_RIGHT_SIGNAL
        | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_ADMIN | HANDLE_RIGHT_TRANSFER;
    cap_object_inc_ref(child_process);
    *parent_process_handle = publish_handle_node_locked(
        parent, parent_table, parent_slot, child_process, parent_ref, rights,
        0, (uint8_t)account_parent);
    cap_tables_unlock_two(parent_table, child_table, irq_state);
    cap_object_destroy(destroy_old);
    cap_table_release(parent_table);
    cap_table_release(child_table);
    return NEVA_STATUS_OK;
}
