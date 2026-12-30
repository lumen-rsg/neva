#include "cap_internal.h"
#include "event.h"
#include "mmu.h"

#define HANDLE_CLOSE_BATCH_CAP 64U

typedef struct {
    NevaObject* destroy[HANDLE_CLOSE_BATCH_CAP];
    NevaEvent* notify[HANDLE_CLOSE_BATCH_CAP];
    uint32_t destroy_count;
    uint32_t notify_count;
    uint32_t domain_accounted_count;
} HandleCloseBatch;

static void record_revoked_event_pid(uint32_t pids[HANDLE_CLOSE_BATCH_CAP],
                                     uint32_t* count, uint32_t pid) {
    for (uint32_t i = 0; i < *count; i++) {
        if (pids[i] == pid) return;
    }
    if (*count < HANDLE_CLOSE_BATCH_CAP) pids[(*count)++] = pid;
}

static int detach_cloexec_locked(NevaThread* t, HandleCloseBatch* batch,
                                 uint32_t* next_slot) {
    if (!t || !t->handles || !batch || !next_slot) return 0;

    uint32_t slot = *next_slot;
    for (; slot < t->handle_count; slot++) {
        if (batch->destroy_count + batch->notify_count >= HANDLE_CLOSE_BATCH_CAP) {
            *next_slot = slot;
            return 1;
        }
        HandleEntry* entry = &t->handles[slot];
        if (!entry->obj || (entry->flags & HANDLE_FLAG_CLOEXEC) == 0) continue;

        NevaObject* obj = entry->obj;
        batch->domain_accounted_count += entry->domain_accounted;
        capref_remove_locked(obj, t, slot);
        cap_clear_entry_locked(entry);

        if (obj->type == NEVA_OBJECT_EVENT) {
            // Keep the event alive while cancellation observes the detached
            // capability; final release runs after capability_lock is dropped.
            obj->ref_count++;
            batch->notify[batch->notify_count++] = (NevaEvent*)obj;
            (void)cap_object_drop_locked(obj);
        } else {
            NevaObject* dead = cap_object_drop_locked(obj);
            if (dead) batch->destroy[batch->destroy_count++] = dead;
        }
    }
    *next_slot = slot;
    return 0;
}

static void finish_close_batch(NevaThread* t, HandleCloseBatch* batch) {
    if (!t || !batch) return;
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
    uint64_t irq_state = cap_lock();
    HandleEntry* entry = cap_entry_locked(t, handle);
    if (!entry) {
        cap_unlock(irq_state);
        return -1;
    }

    uint32_t slot = cap_handle_slot(handle);
    NevaObject* obj = entry->obj;
    int domain_accounted = entry->domain_accounted;
    capref_remove_locked(obj, t, slot);
    cap_clear_entry_locked(entry);

    int notify_event = obj->type == NEVA_OBJECT_EVENT;
    if (notify_event) obj->ref_count++; // Pin across scheduler notification.
    NevaObject* destroy = cap_object_drop_locked(obj);
    cap_unlock(irq_state);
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
    if (source && source->thread_group_leader) source = source->thread_group_leader;
    destination = cap_owner(destination);
    uint64_t irq_state = cap_lock();
    if (!destination || !destination->handles || !source || !source->handles
        || destination->handle_count != 1) {
        cap_unlock(irq_state);
        return -1;
    }

    destination->handle_count = source->handle_count;
    for (uint32_t slot = 1; slot < source->handle_count; slot++) {
        const HandleEntry* source_entry = &source->handles[slot];
        HandleEntry* destination_entry = &destination->handles[slot];
        destination_entry->generation = source_entry->generation;
        if (!source_entry->obj) continue;

        if (capref_insert_locked(source_entry->obj, destination, slot,
                                 source_entry->rights) < 0) {
            for (uint32_t rollback = 1; rollback < slot; rollback++) {
                HandleEntry* rollback_entry = &destination->handles[rollback];
                if (!rollback_entry->obj) continue;
                capref_remove_locked(rollback_entry->obj, destination,
                                     rollback);
                rollback_entry->obj->ref_count--;
                rollback_entry->obj = NULL;
                rollback_entry->rights = 0;
                rollback_entry->flags = 0;
                rollback_entry->domain_accounted = 0;
            }
            destination->handle_count = 1;
            cap_unlock(irq_state);
            return -1;
        }
        destination_entry->obj = source_entry->obj;
        destination_entry->rights = source_entry->rights;
        destination_entry->flags = source_entry->flags;
        destination_entry->domain_accounted = 0;
        destination_entry->obj->ref_count++;
    }
    cap_unlock(irq_state);
    return 0;
}

void process_handle_close_on_exec(NevaThread* t) {
    t = cap_owner(t);
    if (!t) return;

    uint32_t next_slot = 1;
    for (;;) {
        HandleCloseBatch batch = { 0 };
        uint64_t irq_state = cap_lock();
        int more = detach_cloexec_locked(t, &batch, &next_slot);
        cap_unlock(irq_state);
        finish_close_batch(t, &batch);
        if (!more) break;
    }
}

#ifndef NEVA_HOST_TEST
AddressSpace* process_handle_exec_commit(NevaThread* t, AddressSpace* new_as) {
    t = cap_owner(t);
    if (!t || !new_as) return NULL;

    uint32_t next_slot = 1;
    HandleCloseBatch batch = { 0 };
    uint64_t irq_state = cap_lock();
    int more = detach_cloexec_locked(t, &batch, &next_slot);
    AddressSpace* old_as = t->address_space;
    t->address_space = new_as;
    cap_lock_release_only();

    // Keep local IRQs masked between publishing the replacement address-space
    // pointer and activating it; the capability lock is not held during ASID
    // allocation or object callbacks.
    mmu_activate_address_space(new_as);
    spinlock_irq_restore(irq_state);
    finish_close_batch(t, &batch);
    while (more) {
        HandleCloseBatch extra = { 0 };
        irq_state = cap_lock();
        more = detach_cloexec_locked(t, &extra, &next_slot);
        cap_unlock(irq_state);
        finish_close_batch(t, &extra);
    }
    return old_as;
}
#endif

void process_handle_release_all(NevaThread* t) {
    if (!t || t->thread_group_leader != NULL) return;
    uint32_t next_slot = 1;
    HandleEntry* final_handles = NULL;

    for (;;) {
        NevaObject* destroy[HANDLE_CLOSE_BATCH_CAP] = { 0 };
        uint32_t destroy_count = 0;
        uint32_t domain_accounted_count = 0;
        int done = 0;
        uint64_t irq_state = cap_lock();
        if (!t->handles) {
            cap_unlock(irq_state);
            return;
        }
        HandleEntry* handles = t->handles;
        uint32_t count = t->handle_count;
        while (next_slot < count && destroy_count < HANDLE_CLOSE_BATCH_CAP) {
            NevaObject* obj = handles[next_slot].obj;
            domain_accounted_count += handles[next_slot].domain_accounted;
            if (obj) {
                capref_remove_locked(obj, t, next_slot);
                NevaObject* dead = cap_object_drop_locked(obj);
                if (dead) destroy[destroy_count++] = dead;
            }
            handles[next_slot].obj = NULL;
            handles[next_slot].rights = 0;
            handles[next_slot].flags = 0;
            handles[next_slot].domain_accounted = 0;
            next_slot++;
        }
        if (next_slot >= count) {
            t->handles = NULL;
            t->handle_count = 0;
            final_handles = handles;
            done = 1;
        }
        cap_unlock(irq_state);
        for (uint32_t i = 0; i < destroy_count; i++) cap_object_destroy(destroy[i]);
        if (domain_accounted_count) {
            cap_release_domain_handles(t, domain_accounted_count);
        }
        if (done) break;
    }
    kfree(final_handles);
}

int process_handle_revoke(NevaThread* caller, neva_handle_t handle,
                          uint32_t target_pid) {
    caller = cap_owner(caller);
    uint64_t irq_state = cap_lock();
    if (!caller || !caller->handles) {
        cap_unlock(irq_state);
        return -1;
    }
    HandleEntry* caller_entry = cap_entry_locked(caller, handle);
    if (!caller_entry || (caller_entry->rights & HANDLE_RIGHT_TRANSFER) == 0) {
        cap_unlock(irq_state);
        return -1;
    }

    NevaObject* obj = caller_entry->obj;
    obj->ref_count++; // Pin object across all revoke batches and notifications.
    int is_event = obj->type == NEVA_OBJECT_EVENT;
    cap_unlock(irq_state);

    for (;;) {
        CapRef* detached[HANDLE_CLOSE_BATCH_CAP] = { 0 };
        NevaObject* domains[HANDLE_CLOSE_BATCH_CAP] = { 0 };
        uint32_t revoked_holder_pids[HANDLE_CLOSE_BATCH_CAP] = { 0 };
        uint32_t detached_count = 0;
        uint32_t domain_count = 0;
        uint32_t revoked_count = 0;
        int more = 0;

        irq_state = cap_lock();
        CapRef** pp = &obj->cap_refs;
        while (*pp) {
            CapRef* cur = *pp;
            if (cur->holder != caller
                && (target_pid == 0 || cur->holder->id == target_pid)) {
                if (detached_count >= HANDLE_CLOSE_BATCH_CAP) {
                    more = 1;
                    break;
                }
                if (is_event) {
                    record_revoked_event_pid(revoked_holder_pids,
                                             &revoked_count, cur->holder->id);
                }
                if (cur->holder->handles
                    && cur->slot < cur->holder->handle_count) {
                    HandleEntry* holder_entry = &cur->holder->handles[cur->slot];
                    if (holder_entry->domain_accounted
                        && cur->holder->service_domain) {
                        NevaObject* dom =
                            (NevaObject*)(void*)cur->holder->service_domain;
                        dom->ref_count++;
                        domains[domain_count++] = dom;
                    }
                    cap_clear_entry_locked(holder_entry);
                }
                if (obj->ref_count > 0) obj->ref_count--;
                *pp = cur->next;
                detached[detached_count++] = cur;
            } else {
                pp = &cur->next;
            }
        }
        cap_unlock(irq_state);

        for (uint32_t i = 0; i < detached_count; i++) {
            kfree(detached[i]);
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
        if (!more) break;
    }

    object_release(obj);
    return 0;
}
