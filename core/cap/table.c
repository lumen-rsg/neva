#include "cap_internal.h"
#include "event.h"
#include "shm.h"
#include "vm_object.h"

HandleEntry* cap_entry_locked(NevaThread* t, ProcessHandleTable* table,
                              neva_handle_t handle) {
    if (!cap_table_attached_locked(t, table) || handle == NEVA_INVALID_HANDLE) {
        return NULL;
    }

    uint32_t slot = cap_handle_slot(handle);
    if (slot == 0 || slot >= t->handle_count) return NULL;

    HandleEntry* entry = &table->entries[slot];
    if (!entry->obj || entry->generation != cap_handle_generation(handle)) {
        return NULL;
    }
    return entry;
}

neva_handle_t cap_process_register_node_locked(NevaThread* t,
                                               ProcessHandleTable* table,
                                               NevaObject* obj,
                                               uint32_t rights,
                                               uint32_t flags,
                                               uint8_t domain_accounted,
                                               CapRef* host_node) {
    if (!cap_table_attached_locked(t, table)) return NEVA_INVALID_HANDLE;
    uint32_t slot = cap_bitmap_find_free_locked(table);
    if (slot == 0U || slot >= PROCESS_MAX_HANDLES) return NEVA_INVALID_HANDLE;

    HandleEntry* entry = &table->entries[slot];
    capref_link_locked(obj, t, slot, entry, host_node);
    cap_bitmap_mark_used_locked(table, slot);
    if (slot >= t->handle_count) t->handle_count = slot + 1U;

    entry->rights = rights;
    entry->flags = flags;
    entry->domain_accounted = domain_accounted;
    __atomic_store_n(&entry->obj, obj, __ATOMIC_RELEASE);
    cap_object_inc_ref(obj);
    return cap_handle_encode(slot, entry->generation);
}

int handle_table_init(NevaThread* t) {
    if (!t) return -1;
    // kmalloc() returns zeroed memory; only the free-slot bitmap and header
    // fields require non-zero initialization.
    ProcessHandleTable* table = (ProcessHandleTable*)kmalloc(
        sizeof(ProcessHandleTable));
    if (!table) return -1;

    spinlock_init(&table->lock);
    table->table_refs = 1U;
    table->owner = t;
    // Slot 0 is reserved (NEVA_INVALID_HANDLE); slots 1..511 start free.
    table->free_bitmap[0] = ~1ULL;
    for (uint32_t w = 1U; w < PROCESS_HANDLE_BITMAP_WORDS; w++) {
        table->free_bitmap[w] = ~0ULL;
    }

    SpinLock* lookup_stripe = cap_table_lookup_stripe_lock(t);
    uint64_t irq_state = spinlock_acquire_irqsave(lookup_stripe);
    t->handle_count = 1U;
    __atomic_store_n(&t->handles, table->entries, __ATOMIC_RELEASE);
    spinlock_release(lookup_stripe);
    spinlock_irq_restore(irq_state);
    return 0;
}

neva_handle_t process_handle_register_with_flags(NevaThread* t,
                                                 NevaObject* obj,
                                                 uint32_t rights,
                                                 uint32_t handle_flags) {
    if (!obj || (handle_flags & ~HANDLE_FLAGS_MASK) != 0U) {
        return NEVA_INVALID_HANDLE;
    }
    t = cap_owner(t);
    ProcessHandleTable* table = cap_table_pin(t);
    if (!t || (!table && !t->address_space)) {
        return handle_register(obj);
    }
    if (!table) return NEVA_INVALID_HANDLE;

    int account = t->service_domain != NULL;
    if (account && cap_reserve_domain_handles(t, 1) != NEVA_STATUS_OK) {
        cap_table_release(table);
        return NEVA_INVALID_HANDLE;
    }
    CapRef* host_node = NULL;
#ifdef NEVA_HOST_TEST
    host_node = (CapRef*)kmalloc(sizeof(CapRef));
    if (!host_node) {
        if (account) cap_release_domain_handles(t, 1);
        cap_table_release(table);
        return NEVA_INVALID_HANDLE;
    }
#endif

    uint64_t irq_state = cap_table_lock(table);
    neva_handle_t handle = cap_process_register_node_locked(
        t, table, obj, rights, handle_flags, (uint8_t)account, host_node);
    cap_table_unlock(table, irq_state);

    if (handle == NEVA_INVALID_HANDLE) {
#ifdef NEVA_HOST_TEST
        kfree(host_node);
#endif
        if (account) cap_release_domain_handles(t, 1);
    }
    cap_table_release(table);
    return handle;
}

neva_handle_t process_handle_register(NevaThread* t, NevaObject* obj,
                                      uint32_t rights) {
    return process_handle_register_with_flags(t, obj, rights, 0U);
}

NevaObject* process_handle_acquire_with_flags(NevaThread* t,
                                              neva_handle_t handle,
                                              uint32_t required_rights,
                                              uint32_t* rights_out,
                                              uint32_t* flags_out) {
    t = cap_owner(t);
    ProcessHandleTable* table = cap_table_pin(t);
    if (!t || (!table && !t->address_space)) {
        NevaObject* obj = handle_acquire(handle);
        if (obj) {
            if (rights_out) *rights_out = HANDLE_RIGHT_ALL;
            if (flags_out) *flags_out = 0U;
        }
        return obj;
    }
    if (!table) return NULL;

    uint64_t irq_state = cap_table_lock(table);
    NevaObject* obj = NULL;
    HandleEntry* entry = cap_entry_locked(t, table, handle);
    if (entry && (entry->rights & required_rights) == required_rights) {
        obj = entry->obj;
        cap_object_inc_ref(obj);
        if (rights_out) *rights_out = entry->rights;
        if (flags_out) *flags_out = entry->flags;
    }
    cap_table_unlock(table, irq_state);
    cap_table_release(table);
    return obj;
}

NevaObject* process_handle_acquire(NevaThread* t, neva_handle_t handle,
                                   uint32_t required_rights,
                                   uint32_t* rights_out) {
    return process_handle_acquire_with_flags(t, handle, required_rights,
                                             rights_out, NULL);
}

NevaObject* process_handle_acquire_typed(NevaThread* t, neva_handle_t handle,
                                         uint32_t required_rights,
                                         NevaObjectType expected_type,
                                         uint32_t* rights_out) {
    t = cap_owner(t);
    ProcessHandleTable* table = cap_table_pin(t);
    if (!t || (!table && !t->address_space)) {
        NevaObject* obj = handle_acquire(handle);
        if (obj && obj->type != expected_type) {
            object_release(obj);
            return NULL;
        }
        if (obj && rights_out) *rights_out = HANDLE_RIGHT_ALL;
        return obj;
    }
    if (!table) return NULL;

    uint64_t irq_state = cap_table_lock(table);
    NevaObject* obj = NULL;
    HandleEntry* entry = cap_entry_locked(t, table, handle);
    if (entry && (entry->rights & required_rights) == required_rights
        && entry->obj->type == expected_type) {
        obj = entry->obj;
        cap_object_inc_ref(obj);
        if (rights_out) *rights_out = entry->rights;
    }
    cap_table_unlock(table, irq_state);
    cap_table_release(table);
    return obj;
}

NevaObject* process_handle_acquire_rpc(NevaThread* t, neva_handle_t handle,
                                       uint32_t method,
                                       uint32_t* rights_out) {
    t = cap_owner(t);
    ProcessHandleTable* table = cap_table_pin(t);
    if (!table) return NULL;

    uint64_t irq_state = cap_table_lock(table);
    HandleEntry* entry = cap_entry_locked(t, table, handle);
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
        // Pager-backed VMO resize is a privileged pager-control operation:
        // ordinary MAP_SHARED|PROT_WRITE clients carry HANDLE_RIGHT_WRITE
        // without ADMIN and must never resize a file VMO unilaterally.
        if (entry->obj->type == NEVA_OBJECT_VM_OBJECT
            && method == VM_OBJECT_RPC_RESIZE) {
            const VmObject* vmo = (const VmObject*)entry->obj;
            if ((vmo->flags & VM_OBJECT_FLAG_PAGER_BACKED) != 0
                || vmo->pager != NULL) {
                required = HANDLE_RIGHT_RPC | HANDLE_RIGHT_ADMIN;
            }
        }
        if ((entry->rights & required) == required) {
            obj = entry->obj;
            cap_object_inc_ref(obj);
            if (rights_out) *rights_out = entry->rights;
        }
    }
    cap_table_unlock(table, irq_state);
    cap_table_release(table);
    return obj;
}

int process_handle_get_rights(NevaThread* t, neva_handle_t handle,
                              uint32_t* rights_out) {
    if (!rights_out) return -1;
    t = cap_owner(t);
    ProcessHandleTable* table = cap_table_pin(t);
    if (!table) return -1;

    uint64_t irq_state = cap_table_lock(table);
    HandleEntry* entry = cap_entry_locked(t, table, handle);
    int result = -1;
    if (entry) {
        *rights_out = entry->rights;
        result = 0;
    }
    cap_table_unlock(table, irq_state);
    cap_table_release(table);
    return result;
}

NevaStatus process_handle_get_flags(NevaThread* t, neva_handle_t handle,
                                    uint32_t* flags_out) {
    if (!flags_out) return NEVA_STATUS_INVALID_ARGUMENT;
    t = cap_owner(t);
    ProcessHandleTable* table = cap_table_pin(t);
    if (!table) return NEVA_STATUS_BAD_HANDLE;

    uint64_t irq_state = cap_table_lock(table);
    HandleEntry* entry = cap_entry_locked(t, table, handle);
    NevaStatus status = NEVA_STATUS_BAD_HANDLE;
    if (entry) {
        *flags_out = entry->flags;
        status = NEVA_STATUS_OK;
    }
    cap_table_unlock(table, irq_state);
    cap_table_release(table);
    return status;
}

NevaStatus process_handle_set_flags(NevaThread* t, neva_handle_t handle,
                                    uint32_t flags) {
    if ((flags & ~HANDLE_FLAGS_MASK) != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    t = cap_owner(t);
    ProcessHandleTable* table = cap_table_pin(t);
    if (!table) return NEVA_STATUS_BAD_HANDLE;

    uint64_t irq_state = cap_table_lock(table);
    HandleEntry* entry = cap_entry_locked(t, table, handle);
    NevaStatus status = NEVA_STATUS_BAD_HANDLE;
    if (entry) {
        entry->flags = flags;
        status = NEVA_STATUS_OK;
    }
    cap_table_unlock(table, irq_state);
    cap_table_release(table);
    return status;
}

int process_handle_attenuate(NevaThread* t, neva_handle_t handle,
                             uint32_t requested_rights) {
    t = cap_owner(t);
    ProcessHandleTable* table = cap_table_pin(t);
    if (!table) return -1;

    uint64_t irq_state = cap_table_lock(table);
    HandleEntry* entry = cap_entry_locked(t, table, handle);
    int result = -1;
    if (entry) {
        entry->rights &= requested_rights;
        result = 0;
    }
    cap_table_unlock(table, irq_state);
    cap_table_release(table);
    return result;
}

neva_handle_t process_handle_copy(NevaThread* t, neva_handle_t src,
                                  uint32_t attenuated_rights) {
    t = cap_owner(t);
    ProcessHandleTable* table = cap_table_pin(t);
    if (!table) return NEVA_INVALID_HANDLE;

    int account = t->service_domain != NULL;
    if (account && cap_reserve_domain_handles(t, 1) != NEVA_STATUS_OK) {
        cap_table_release(table);
        return NEVA_INVALID_HANDLE;
    }
    CapRef* host_node = NULL;
#ifdef NEVA_HOST_TEST
    host_node = (CapRef*)kmalloc(sizeof(CapRef));
    if (!host_node) {
        if (account) cap_release_domain_handles(t, 1);
        cap_table_release(table);
        return NEVA_INVALID_HANDLE;
    }
#endif

    uint64_t irq_state = cap_table_lock(table);
    HandleEntry* entry = cap_entry_locked(t, table, src);
    neva_handle_t handle = NEVA_INVALID_HANDLE;
    if (entry) {
        // Attenuate: can only reduce rights, never add new ones.
        uint32_t new_rights = entry->rights & attenuated_rights;
        handle = cap_process_register_node_locked(
            t, table, entry->obj, new_rights, 0U, (uint8_t)account, host_node);
    }
    cap_table_unlock(table, irq_state);

    if (handle == NEVA_INVALID_HANDLE) {
#ifdef NEVA_HOST_TEST
        kfree(host_node);
#endif
        if (account) cap_release_domain_handles(t, 1);
    }
    cap_table_release(table);
    return handle;
}

neva_handle_t process_handle_transfer(NevaThread* source,
                                      NevaThread* destination,
                                      neva_handle_t source_handle,
                                      uint32_t requested_rights) {
    source = cap_owner(source);
    destination = cap_owner(destination);
    if (!source || !destination) return NEVA_INVALID_HANDLE;
    ProcessHandleTable* src_table = cap_table_pin(source);
    ProcessHandleTable* dst_table = cap_table_pin(destination);
    if (!src_table || !dst_table) {
        cap_table_release(src_table);
        cap_table_release(dst_table);
        return NEVA_INVALID_HANDLE;
    }

    int account = destination->service_domain != NULL;
    if (account
        && cap_reserve_domain_handles(destination, 1) != NEVA_STATUS_OK) {
        cap_table_release(src_table);
        cap_table_release(dst_table);
        return NEVA_INVALID_HANDLE;
    }
    CapRef* host_node = NULL;
#ifdef NEVA_HOST_TEST
    host_node = (CapRef*)kmalloc(sizeof(CapRef));
    if (!host_node) {
        if (account) cap_release_domain_handles(destination, 1);
        cap_table_release(src_table);
        cap_table_release(dst_table);
        return NEVA_INVALID_HANDLE;
    }
#endif

    uint64_t irq_state = cap_tables_lock_two(src_table, dst_table);
    HandleEntry* entry = cap_entry_locked(source, src_table, source_handle);
    neva_handle_t handle = NEVA_INVALID_HANDLE;
    if (entry && (entry->rights & HANDLE_RIGHT_TRANSFER) != 0U) {
        uint32_t transferred_rights = entry->rights & requested_rights;
        handle = cap_process_register_node_locked(
            destination, dst_table, entry->obj, transferred_rights, 0U,
            (uint8_t)account, host_node);
    }
    cap_tables_unlock_two(src_table, dst_table, irq_state);

    if (handle == NEVA_INVALID_HANDLE) {
#ifdef NEVA_HOST_TEST
        kfree(host_node);
#endif
        if (account) cap_release_domain_handles(destination, 1);
    }
    cap_table_release(src_table);
    cap_table_release(dst_table);
    return handle;
}

neva_handle_t process_handle_move(NevaThread* source,
                                  NevaThread* destination,
                                  neva_handle_t source_handle,
                                  uint32_t requested_rights) {
    source = cap_owner(source);
    destination = cap_owner(destination);
    if (!source || !destination) return NEVA_INVALID_HANDLE;
    ProcessHandleTable* src_table = cap_table_pin(source);
    ProcessHandleTable* dst_table = cap_table_pin(destination);
    if (!src_table || !dst_table) {
        cap_table_release(src_table);
        cap_table_release(dst_table);
        return NEVA_INVALID_HANDLE;
    }

    int account_dst = destination->service_domain != NULL;
    if (account_dst
        && cap_reserve_domain_handles(destination, 1) != NEVA_STATUS_OK) {
        cap_table_release(src_table);
        cap_table_release(dst_table);
        return NEVA_INVALID_HANDLE;
    }

    neva_handle_t handle = NEVA_INVALID_HANDLE;
    int src_accounted = 0;
    NevaEvent* removed_event = NULL;

    uint64_t irq_state = cap_tables_lock_two(src_table, dst_table);
    HandleEntry* src_entry = cap_entry_locked(source, src_table, source_handle);
    if (src_entry && cap_table_attached_locked(destination, dst_table)
        && (src_entry->rights & HANDLE_RIGHT_TRANSFER) != 0U) {
        uint32_t dst_slot = cap_bitmap_find_free_locked(dst_table);
        if (dst_slot != 0U && dst_slot < PROCESS_MAX_HANDLES) {
            uint32_t src_slot = cap_handle_slot(source_handle);
            NevaObject* obj = src_entry->obj;
            uint32_t new_rights = src_entry->rights & requested_rights;
            src_accounted = src_entry->domain_accounted;

            HandleEntry* dst_entry = &dst_table->entries[dst_slot];
            capref_move_locked(obj, src_entry, destination, dst_slot, dst_entry);
            cap_clear_entry_locked(src_table, src_slot);

            cap_bitmap_mark_used_locked(dst_table, dst_slot);
            if (dst_slot >= destination->handle_count) {
                destination->handle_count = dst_slot + 1U;
            }
            dst_entry->rights = new_rights;
            dst_entry->flags = 0U;
            dst_entry->domain_accounted = (uint8_t)account_dst;
            __atomic_store_n(&dst_entry->obj, obj, __ATOMIC_RELEASE);
            handle = cap_handle_encode(dst_slot, dst_entry->generation);

            if (obj->type == NEVA_OBJECT_EVENT
                || obj->type == NEVA_OBJECT_WAITSET) {
                cap_object_inc_ref(obj);
                removed_event = (NevaEvent*)obj;
            }
        }
    }
    cap_tables_unlock_two(src_table, dst_table, irq_state);

    if (handle == NEVA_INVALID_HANDLE) {
        if (account_dst) cap_release_domain_handles(destination, 1);
        cap_table_release(src_table);
        cap_table_release(dst_table);
        return NEVA_INVALID_HANDLE;
    }
    if (removed_event) {
        event_capability_removed(removed_event, source->id);
        object_release(&removed_event->base);
    }
    if (src_accounted) cap_release_domain_handles(source, 1);
    cap_table_release(src_table);
    cap_table_release(dst_table);
    return handle;
}
