#include "cap_internal.h"

// Index 0 is reserved for NEVA_INVALID_HANDLE.
static NevaObject* handle_table[CAP_MAX_GLOBAL_HANDLES] = { 0 };
static neva_handle_t next_free = 1;
static SpinLock capability_lock = { 0 };

uint64_t cap_lock(void) {
    return spinlock_acquire_irqsave(&capability_lock);
}

void cap_unlock(uint64_t irq_state) {
    spinlock_release(&capability_lock);
    spinlock_irq_restore(irq_state);
}

void cap_lock_release_only(void) {
    spinlock_release(&capability_lock);
}

int capref_insert_locked(NevaObject* obj, NevaThread* holder,
                         uint32_t slot, uint32_t rights) {
    CapRef* ref = (CapRef*)kmalloc(sizeof(CapRef));
    if (!ref) return -1;
    capref_insert_node_locked(obj, ref, holder, slot, rights);
    return 0;
}

void capref_insert_node_locked(NevaObject* obj, CapRef* ref,
                               NevaThread* holder, uint32_t slot,
                               uint32_t rights) {
    ref->holder = holder;
    ref->slot = slot;
    ref->rights = rights;
    ref->next = obj->cap_refs;
    obj->cap_refs = ref;
}

CapRef* capref_detach_locked(NevaObject* obj, NevaThread* holder,
                             uint32_t slot) {
    CapRef** link = &obj->cap_refs;
    while (*link) {
        CapRef* current = *link;
        if (current->holder == holder && current->slot == slot) {
            *link = current->next;
            current->next = NULL;
            return current;
        }
        link = &current->next;
    }
    return NULL;
}

void capref_remove_locked(NevaObject* obj, NevaThread* holder, uint32_t slot) {
    CapRef* removed = capref_detach_locked(obj, holder, slot);
    if (removed) kfree(removed);
}

neva_handle_t cap_global_register_locked(NevaObject* obj) {
    for (uint32_t attempts = 0; attempts < CAP_MAX_GLOBAL_HANDLES - 1;
         attempts++) {
        neva_handle_t h = next_free;
        next_free++;
        if (next_free >= CAP_MAX_GLOBAL_HANDLES) next_free = 1;
        if (handle_table[h]) continue;

        handle_table[h] = obj;
        obj->ref_count++;
        return h;
    }
    return NEVA_INVALID_HANDLE;
}

NevaObject* cap_global_lookup_locked(neva_handle_t handle) {
    if (handle == NEVA_INVALID_HANDLE || handle >= CAP_MAX_GLOBAL_HANDLES) {
        return NULL;
    }
    return handle_table[handle];
}

NevaObject* cap_object_drop_locked(NevaObject* obj) {
    if (!obj || obj->ref_count == 0) return NULL;
    obj->ref_count--;
    return obj->ref_count == 0 && obj->vtable && obj->vtable->destroy
        ? obj : NULL;
}

void cap_object_destroy(NevaObject* obj) {
    if (obj) obj->vtable->destroy(obj);
}

neva_handle_t handle_register(NevaObject* obj) {
    if (!obj) return NEVA_INVALID_HANDLE;
    uint64_t irq_state = cap_lock();
    neva_handle_t handle = cap_global_register_locked(obj);
    cap_unlock(irq_state);
    return handle;
}

neva_handle_t handle_register_owned(NevaObject* obj) {
    neva_handle_t h = handle_register(obj);
    // Owned registration is only for newly constructed, unpublished objects;
    // the caller transfers that constructor reference even on failure.
    if (h == NEVA_INVALID_HANDLE && obj && obj->vtable
        && obj->vtable->destroy) {
        obj->vtable->destroy(obj);
    }
    return h;
}

NevaObject* handle_acquire(neva_handle_t handle) {
    if (handle == NEVA_INVALID_HANDLE || handle >= CAP_MAX_GLOBAL_HANDLES) {
        return NULL;
    }
    uint64_t irq_state = cap_lock();
    NevaObject* obj = handle_table[handle];
    if (obj) obj->ref_count++;
    cap_unlock(irq_state);
    return obj;
}

NevaObject* object_acquire(NevaObject* obj) {
    if (!obj) return NULL;
    uint64_t irq_state = cap_lock();
    obj->ref_count++;
    cap_unlock(irq_state);
    return obj;
}

void object_release(NevaObject* obj) {
    if (!obj) return;
    uint64_t irq_state = cap_lock();
    NevaObject* destroy = cap_object_drop_locked(obj);
    cap_unlock(irq_state);
    cap_object_destroy(destroy);
}

void handle_release(neva_handle_t handle) {
    if (handle == NEVA_INVALID_HANDLE || handle >= CAP_MAX_GLOBAL_HANDLES) {
        return;
    }
    uint64_t irq_state = cap_lock();
    NevaObject* obj = handle_table[handle];
    handle_table[handle] = NULL;
    NevaObject* destroy = cap_object_drop_locked(obj);
    cap_unlock(irq_state);
    cap_object_destroy(destroy);
}

void handle_replace(neva_handle_t handle, NevaObject* obj) {
    if (handle == NEVA_INVALID_HANDLE || handle >= CAP_MAX_GLOBAL_HANDLES
        || !obj) {
        return;
    }
    uint64_t irq_state = cap_lock();
    NevaObject* old = handle_table[handle];
    NevaObject* destroy = NULL;
    if (old != obj) {
        obj->ref_count++;
        handle_table[handle] = obj;
        destroy = cap_object_drop_locked(old);
    }
    cap_unlock(irq_state);
    cap_object_destroy(destroy);
}
