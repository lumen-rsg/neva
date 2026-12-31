#include "cap_internal.h"
#include "event.h"
#include "mmu.h"

#define HANDLE_CLOSE_BATCH_CAP 64U

typedef struct {
    NevaObject* destroy[HANDLE_CLOSE_BATCH_CAP];
    NevaEvent* notify[HANDLE_CLOSE_BATCH_CAP];
#ifdef NEVA_HOST_TEST
    CapRef* freed_refs[HANDLE_CLOSE_BATCH_CAP];
    uint32_t freed_ref_count;
#endif
    uint32_t destroy_count;
    uint32_t notify_count;
    uint32_t domain_accounted_count;
} HandleCloseBatch;

typedef struct {
    ProcessHandleTable* table;
    uint32_t slot;
} RevokeCandidate;

static void record_revoked_event_pid(uint32_t pids[HANDLE_CLOSE_BATCH_CAP],
                                     uint32_t* count, uint32_t pid) {
    for (uint32_t i = 0; i < *count; i++) {
        if (pids[i] == pid) return;
    }
    if (*count < HANDLE_CLOSE_BATCH_CAP) pids[(*count)++] = pid;
}

static int detach_cloexec_locked(NevaThread* t, ProcessHandleTable* table,
                                 HandleCloseBatch* batch,
                                 uint32_t* next_slot) {
    if (!cap_table_attached_locked(t, table) || !batch || !next_slot) return 0;

    uint32_t start = *next_slot;
    uint32_t limit = t->handle_count;
    if (limit > PROCESS_MAX_HANDLES) limit = PROCESS_MAX_HANDLES;

    for (uint32_t w = start >> 6; w < PROCESS_HANDLE_BITMAP_WORDS; w++) {
        uint32_t base = w * 64U;
        if (base >= limit) break;
        uint64_t occupied = ~table->free_bitmap[w];
        if (w == 0U) occupied &= ~1ULL; // Slot 0 is always reserved.
        if (base < start) {
            occupied &= (~0ULL << (start - base));
        }
        while (occupied != 0ULL) {
            uint32_t bit = (uint32_t)__builtin_ctzll(occupied);
            uint32_t slot = base + bit;
            if (slot >= limit) {
                *next_slot = limit;
                return 0;
            }
            if (batch->destroy_count + batch->notify_count
                    >= HANDLE_CLOSE_BATCH_CAP
#ifdef NEVA_HOST_TEST
                || batch->freed_ref_count >= HANDLE_CLOSE_BATCH_CAP
#endif
                ) {
                *next_slot = slot;
                return 1;
            }
            occupied &= occupied - 1ULL;
            HandleEntry* entry = &table->entries[slot];
            if (!entry->obj || (entry->flags & HANDLE_FLAG_CLOEXEC) == 0U) {
                continue;
            }

            NevaObject* obj = entry->obj;
            batch->domain_accounted_count += entry->domain_accounted;
            CapRef* detached = capref_unlink_locked(obj, entry);
#ifdef NEVA_HOST_TEST
            if (detached) batch->freed_refs[batch->freed_ref_count++] = detached;
#else
            (void)detached;
#endif
            cap_clear_entry_locked(table, slot);

            if (obj->type == NEVA_OBJECT_EVENT
                || obj->type == NEVA_OBJECT_WAITSET) {
                // Transfer the handle's reference directly to batch->notify so
                // the event/waitset stays pinned across scheduler notification.
                batch->notify[batch->notify_count++] = (NevaEvent*)obj;
            } else {
                NevaObject* dead = cap_object_drop_atomic(obj);
                if (dead) batch->destroy[batch->destroy_count++] = dead;
            }
        }
    }
    *next_slot = limit;
    return 0;
}

static void finish_close_batch(NevaThread* t, HandleCloseBatch* batch) {
    if (!t || !batch) return;
#ifdef NEVA_HOST_TEST
    for (uint32_t i = 0; i < batch->freed_ref_count; i++) {
        kfree(batch->freed_refs[i]);
    }
#endif
    for (uint32_t i = 0; i < batch->notify_count; i++) {
        event_capability_removed(batch->notify[i], t->id);
        object_release(&batch->notify[i]->base);
    }
    for (uint32_t i = 0; i < batch->destroy_count; i++) {
        cap_object_destroy(batch->destroy[i]);
    }
    if (batch->domain_accounted_count) {
        cap_release_domain_handles(t, batch->domain_accounted_count);
    }
}

int process_handle_release(NevaThread* t, neva_handle_t handle) {
    t = cap_owner(t);
    ProcessHandleTable* table = cap_table_pin(t);
    if (!table) return -1;

    uint64_t irq_state = cap_table_lock(table);
    HandleEntry* entry = cap_entry_locked(t, table, handle);
    if (!entry) {
        cap_table_unlock(table, irq_state);
        cap_table_release(table);
        return -1;
    }

    uint32_t slot = cap_handle_slot(handle);
    NevaObject* obj = entry->obj;
    int domain_accounted = entry->domain_accounted;
    CapRef* detached = capref_unlink_locked(obj, entry);
    cap_clear_entry_locked(table, slot);

    int notify_event = obj->type == NEVA_OBJECT_EVENT
        || obj->type == NEVA_OBJECT_WAITSET;
    NevaObject* destroy = notify_event ? NULL : cap_object_drop_atomic(obj);
    cap_table_unlock(table, irq_state);
    cap_table_release(table);

#ifdef NEVA_HOST_TEST
    if (detached) kfree(detached);
#else
    (void)detached;
#endif
    if (notify_event) {
        event_capability_removed((NevaEvent*)obj, t->id);
        object_release(obj);
    } else {
        cap_object_destroy(destroy);
    }
    if (domain_accounted) cap_release_domain_handles(t, 1);
    return 0;
}

int process_handle_clone_all(NevaThread* destination, const NevaThread* source) {
    NevaThread* src = (NevaThread*)source;
    if (src && src->thread_group_leader) src = src->thread_group_leader;
    destination = cap_owner(destination);
    if (!destination || !src || destination == src) return -1;

    ProcessHandleTable* src_table = cap_table_pin(src);
    ProcessHandleTable* dst_table = cap_table_pin(destination);
    if (!src_table || !dst_table) {
        cap_table_release(src_table);
        cap_table_release(dst_table);
        return -1;
    }

#ifdef NEVA_HOST_TEST
    CapRef* host_nodes[PROCESS_MAX_HANDLES] = { 0 };
    uint32_t host_cap = 0U;
    for (;;) {
        uint32_t needed = 0U;
        uint64_t irq_state = cap_tables_lock_two(src_table, dst_table);
        if (!cap_table_attached_locked(src, src_table)
            || !cap_table_attached_locked(destination, dst_table)
            || destination->handle_count != 1U) {
            cap_tables_unlock_two(src_table, dst_table, irq_state);
            for (uint32_t i = 0; i < host_cap; i++) kfree(host_nodes[i]);
            cap_table_release(src_table);
            cap_table_release(dst_table);
            return -1;
        }
        for (uint32_t w = 0; w < PROCESS_HANDLE_BITMAP_WORDS; w++) {
            uint64_t occ = ~src_table->free_bitmap[w];
            if (w == 0U) occ &= ~1ULL;
            needed += (uint32_t)__builtin_popcountll(occ);
        }
        if (needed <= host_cap) {
            uint32_t node_idx = 0U;
            destination->handle_count = src->handle_count;
            for (uint32_t w = 0; w < PROCESS_HANDLE_BITMAP_WORDS; w++) {
                dst_table->free_bitmap[w] = src_table->free_bitmap[w];
            }
            for (uint32_t slot = 1U; slot < src->handle_count; slot++) {
                const HandleEntry* se = &src_table->entries[slot];
                HandleEntry* de = &dst_table->entries[slot];
                de->generation = se->generation;
                if (!se->obj) continue;
                capref_link_locked(se->obj, destination, slot, de,
                                   host_nodes[node_idx++]);
                de->rights = se->rights;
                de->flags = se->flags;
                de->domain_accounted = 0;
                __atomic_store_n(&de->obj, se->obj, __ATOMIC_RELEASE);
                cap_object_inc_ref(se->obj);
            }
            cap_tables_unlock_two(src_table, dst_table, irq_state);
            for (uint32_t i = node_idx; i < host_cap; i++) kfree(host_nodes[i]);
            cap_table_release(src_table);
            cap_table_release(dst_table);
            return 0;
        }
        cap_tables_unlock_two(src_table, dst_table, irq_state);
        while (host_cap < needed) {
            host_nodes[host_cap] = (CapRef*)kmalloc(sizeof(CapRef));
            if (!host_nodes[host_cap]) {
                for (uint32_t i = 0; i < host_cap; i++) kfree(host_nodes[i]);
                cap_table_release(src_table);
                cap_table_release(dst_table);
                return -1;
            }
            host_cap++;
        }
    }
#else
    uint64_t irq_state = cap_tables_lock_two(src_table, dst_table);
    if (!cap_table_attached_locked(src, src_table)
        || !cap_table_attached_locked(destination, dst_table)
        || destination->handle_count != 1U) {
        cap_tables_unlock_two(src_table, dst_table, irq_state);
        cap_table_release(src_table);
        cap_table_release(dst_table);
        return -1;
    }
    uint32_t limit = src->handle_count;
    destination->handle_count = limit;
    for (uint32_t w = 0; w < PROCESS_HANDLE_BITMAP_WORDS; w++) {
        dst_table->free_bitmap[w] = src_table->free_bitmap[w];
    }
    for (uint32_t slot = 1U; slot < limit; slot++) {
        dst_table->entries[slot].generation = src_table->entries[slot].generation;
    }
    for (uint32_t w = 0; w < PROCESS_HANDLE_BITMAP_WORDS; w++) {
        uint32_t base = w * 64U;
        if (base >= limit) break;
        uint64_t occ = ~src_table->free_bitmap[w];
        if (w == 0U) occ &= ~1ULL;
        while (occ != 0ULL) {
            uint32_t bit = (uint32_t)__builtin_ctzll(occ);
            occ &= occ - 1ULL;
            uint32_t slot = base + bit;
            if (slot >= limit) break;
            const HandleEntry* se = &src_table->entries[slot];
            HandleEntry* de = &dst_table->entries[slot];
            if (!se->obj) continue;
            capref_link_locked(se->obj, destination, slot, de, NULL);
            de->rights = se->rights;
            de->flags = se->flags;
            de->domain_accounted = 0;
            __atomic_store_n(&de->obj, se->obj, __ATOMIC_RELEASE);
            cap_object_inc_ref(se->obj);
        }
    }
    cap_tables_unlock_two(src_table, dst_table, irq_state);
    cap_table_release(src_table);
    cap_table_release(dst_table);
    return 0;
#endif
}

void process_handle_close_on_exec(NevaThread* t) {
    t = cap_owner(t);
    ProcessHandleTable* table = cap_table_pin(t);
    if (!table) return;

    uint32_t next_slot = 1;
    for (;;) {
        HandleCloseBatch batch = { 0 };
        uint64_t irq_state = cap_table_lock(table);
        int more = detach_cloexec_locked(t, table, &batch, &next_slot);
        cap_table_unlock(table, irq_state);
        finish_close_batch(t, &batch);
        if (!more) break;
    }
    cap_table_release(table);
}

#ifndef NEVA_HOST_TEST
AddressSpace* process_handle_exec_commit(NevaThread* t, AddressSpace* new_as) {
    t = cap_owner(t);
    if (!t || !new_as) return NULL;
    ProcessHandleTable* table = cap_table_pin(t);
    if (!table) return NULL;

    uint32_t next_slot = 1;
    HandleCloseBatch batch = { 0 };
    uint64_t irq_state = cap_table_lock(table);
    if (!cap_table_attached_locked(t, table)) {
        cap_table_unlock(table, irq_state);
        cap_table_release(table);
        return NULL;
    }
    int more = detach_cloexec_locked(t, table, &batch, &next_slot);
    AddressSpace* old_as = t->address_space;
    t->address_space = new_as;
    spinlock_release(&table->lock);

    // Keep local IRQs masked between publishing the replacement address-space
    // pointer and activating it; the table lock is not held during ASID
    // allocation or object callbacks.
    mmu_activate_address_space(new_as);
    spinlock_irq_restore(irq_state);
    finish_close_batch(t, &batch);
    while (more) {
        HandleCloseBatch extra = { 0 };
        irq_state = cap_table_lock(table);
        more = detach_cloexec_locked(t, table, &extra, &next_slot);
        cap_table_unlock(table, irq_state);
        finish_close_batch(t, &extra);
    }
    cap_table_release(table);
    return old_as;
}
#endif

void process_handle_release_all(NevaThread* t) {
    if (!t || t->thread_group_leader != NULL) return;
    ProcessHandleTable* table = cap_table_pin(t);
    if (!table) return;

    int detached_owner = 0;
    uint32_t next_slot = 1;
    for (;;) {
        NevaObject* destroy[HANDLE_CLOSE_BATCH_CAP] = { 0 };
#ifdef NEVA_HOST_TEST
        CapRef* freed_refs[HANDLE_CLOSE_BATCH_CAP] = { 0 };
        uint32_t freed_ref_count = 0;
#endif
        uint32_t destroy_count = 0;
        uint32_t domain_accounted_count = 0;
        int done = 0;

        uint64_t irq_state = cap_table_lock(table);
        if (!cap_table_attached_locked(t, table)) {
            cap_table_unlock(table, irq_state);
            break;
        }
        uint32_t limit = t->handle_count;
        if (limit > PROCESS_MAX_HANDLES) limit = PROCESS_MAX_HANDLES;
        int batch_full = 0;

        for (uint32_t w = next_slot >> 6;
             w < PROCESS_HANDLE_BITMAP_WORDS && !batch_full; w++) {
            uint32_t base = w * 64U;
            if (base >= limit) break;
            uint64_t occupied = ~table->free_bitmap[w];
            if (w == 0U) occupied &= ~1ULL;
            if (base < next_slot) {
                occupied &= (~0ULL << (next_slot - base));
            }
            while (occupied != 0ULL) {
                uint32_t bit = (uint32_t)__builtin_ctzll(occupied);
                uint32_t slot = base + bit;
                if (slot >= limit) break;
                if (destroy_count >= HANDLE_CLOSE_BATCH_CAP
#ifdef NEVA_HOST_TEST
                    || freed_ref_count >= HANDLE_CLOSE_BATCH_CAP
#endif
                    ) {
                    next_slot = slot;
                    batch_full = 1;
                    break;
                }
                occupied &= occupied - 1ULL;
                HandleEntry* entry = &table->entries[slot];
                NevaObject* obj = entry->obj;
                domain_accounted_count += entry->domain_accounted;
                if (obj) {
                    CapRef* detached = capref_unlink_locked(obj, entry);
#ifdef NEVA_HOST_TEST
                    if (detached) freed_refs[freed_ref_count++] = detached;
#else
                    (void)detached;
#endif
                    NevaObject* dead = cap_object_drop_atomic(obj);
                    if (dead) destroy[destroy_count++] = dead;
                }
                cap_clear_entry_locked(table, slot);
            }
        }
        if (!batch_full) {
            SpinLock* lookup_stripe = cap_table_lookup_stripe_lock(t);
            spinlock_acquire(lookup_stripe);
            __atomic_store_n(&t->handles, (HandleEntry*)NULL, __ATOMIC_RELEASE);
            t->handle_count = 0;
            spinlock_release(lookup_stripe);
            detached_owner = 1;
            done = 1;
        }
        cap_table_unlock(table, irq_state);

#ifdef NEVA_HOST_TEST
        for (uint32_t i = 0; i < freed_ref_count; i++) kfree(freed_refs[i]);
#endif
        for (uint32_t i = 0; i < destroy_count; i++) {
            cap_object_destroy(destroy[i]);
        }
        if (domain_accounted_count) {
            cap_release_domain_handles(t, domain_accounted_count);
        }
        if (done) break;
    }
    if (detached_owner) cap_table_release(table);
    cap_table_release(table);
}

static int cap_caller_may_revoke_holder(const NevaThread* caller,
                                        const NevaThread* holder) {
    if (!caller || !holder) return 0;
    NevaCredSnapshot caller_cred = thread_cred_snapshot(caller);
    if (caller_cred.euid == 0U) return 1;
    NevaCredSnapshot holder_cred = thread_cred_snapshot(holder);
    return holder_cred.euid != 0U && holder_cred.euid == caller_cred.euid;
}

int process_handle_revoke(NevaThread* caller, neva_handle_t handle,
                          uint32_t target_pid) {
    caller = cap_owner(caller);
    ProcessHandleTable* caller_table = cap_table_pin(caller);
    if (!caller_table) return -1;

    uint64_t irq_state = cap_table_lock(caller_table);
    HandleEntry* caller_entry = cap_entry_locked(caller, caller_table, handle);
    if (!caller_entry || (caller_entry->rights & HANDLE_RIGHT_TRANSFER) == 0U) {
        cap_table_unlock(caller_table, irq_state);
        cap_table_release(caller_table);
        return -1;
    }
    NevaObject* obj = caller_entry->obj;
    cap_object_inc_ref(obj); // Pin object across all revoke batches.
    int is_event = obj->type == NEVA_OBJECT_EVENT
        || obj->type == NEVA_OBJECT_WAITSET;
    cap_table_unlock(caller_table, irq_state);
    cap_table_release(caller_table);

    SpinLock* stripe = cap_ref_stripe_lock(obj);

    for (;;) {
        RevokeCandidate candidates[HANDLE_CLOSE_BATCH_CAP];
        uint32_t cand_count = 0;
        int more = 0;
        int access_denied = 0;

        irq_state = spinlock_acquire_irqsave(stripe);
        for (CapRef* cur = obj->cap_refs; cur; cur = cur->next) {
            NevaThread* holder = cur->holder;
            if (!holder || holder == caller) continue;
            if (target_pid != 0U && holder->id != target_pid) continue;
            if (!cap_caller_may_revoke_holder(caller, holder)) {
                if (target_pid != 0U) {
                    access_denied = 1;
                    break;
                }
                continue;
            }
            if (cand_count >= HANDLE_CLOSE_BATCH_CAP) {
                more = 1;
                break;
            }
            HandleEntry* entries = __atomic_load_n(&holder->handles,
                                                   __ATOMIC_ACQUIRE);
            if (!entries) continue;
            ProcessHandleTable* target_table = cap_table_from_entries(entries);
#ifdef NEVA_HOST_TEST
            uint32_t slot = cur->slot;
#else
            HandleEntry* entry = (HandleEntry*)(void*)(
                (uint8_t*)cur - offsetof(HandleEntry, cap_ref));
            uint32_t slot = (uint32_t)(entry - entries);
#endif
            cap_table_acquire(target_table);
            candidates[cand_count++] = (RevokeCandidate){
                .table = target_table,
                .slot = slot,
            };
        }
        spinlock_release(stripe);
        spinlock_irq_restore(irq_state);

        if (access_denied) {
            for (uint32_t i = 0; i < cand_count; i++) {
                cap_table_release(candidates[i].table);
            }
            object_release(obj);
            return NEVA_STATUS_ACCESS_DENIED;
        }
        if (cand_count == 0U) break;

        NevaObject* domains[HANDLE_CLOSE_BATCH_CAP] = { 0 };
        uint32_t revoked_holder_pids[HANDLE_CLOSE_BATCH_CAP] = { 0 };
        uint32_t domain_count = 0;
        uint32_t revoked_count = 0;

        for (uint32_t i = 0; i < cand_count; i++) {
            ProcessHandleTable* target_table = candidates[i].table;
            uint32_t slot = candidates[i].slot;
            CapRef* detached = NULL;

            irq_state = cap_table_lock(target_table);
            if (slot > 0U && slot < PROCESS_MAX_HANDLES) {
                HandleEntry* holder_entry = &target_table->entries[slot];
                if (holder_entry->obj == obj) {
                    NevaThread* holder = target_table->owner;
                    if (!cap_caller_may_revoke_holder(caller, holder)) {
                        if (target_pid != 0U) access_denied = 1;
                    } else {
                        if (cap_table_attached_locked(holder, target_table)) {
                            if (is_event) {
                                record_revoked_event_pid(revoked_holder_pids,
                                                         &revoked_count,
                                                         holder->id);
                            }
                            if (holder_entry->domain_accounted
                                && holder->service_domain) {
                                NevaObject* dom =
                                    (NevaObject*)(void*)holder->service_domain;
                                cap_object_inc_ref(dom);
                                domains[domain_count++] = dom;
                            }
                        }
                        detached = capref_unlink_locked(obj, holder_entry);
                        cap_clear_entry_locked(target_table, slot);
                        // Caller holds an explicit pin on obj so ref_count stays > 0.
                        (void)cap_object_drop_atomic(obj);
                    }
                }
            }
            cap_table_unlock(target_table, irq_state);

#ifdef NEVA_HOST_TEST
            if (detached) kfree(detached);
#else
            (void)detached;
#endif
            cap_table_release(target_table);
        }

        for (uint32_t i = 0; i < domain_count; i++) {
            cap_release_domain_handles_object(domains[i], 1);
            object_release(domains[i]);
        }
        if (is_event) {
            for (uint32_t i = 0; i < revoked_count; i++) {
                event_capability_removed((NevaEvent*)obj,
                                         revoked_holder_pids[i]);
            }
        }
        if (access_denied) {
            object_release(obj);
            return NEVA_STATUS_ACCESS_DENIED;
        }
        if (!more) break;
    }

    object_release(obj);
    return 0;
}
