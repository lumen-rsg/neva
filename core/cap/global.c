#include "cap_internal.h"

#define CAP_REF_LOCK_STRIPES 64U

typedef struct {
    _Alignas(64) SpinLock lock;
    uint8_t pad[64U - sizeof(SpinLock)];
} CapAlignedLock;

// Index 0 is reserved for NEVA_INVALID_HANDLE.
static NevaObject* handle_table[CAP_MAX_GLOBAL_HANDLES] = { 0 };
static neva_handle_t next_free = 1;
static CapAlignedLock capability_lock = { 0 };
static CapAlignedLock g_cap_ref_stripes[CAP_REF_LOCK_STRIPES] = { 0 };
static CapAlignedLock g_cap_table_lookup_stripes[CAP_REF_LOCK_STRIPES] = { 0 };

uint64_t cap_lock(void) {
    return spinlock_acquire_irqsave(&capability_lock.lock);
}

void cap_unlock(uint64_t irq_state) {
    spinlock_release(&capability_lock.lock);
    spinlock_irq_restore(irq_state);
}

void cap_lock_release_only(void) {
    spinlock_release(&capability_lock.lock);
}

SpinLock* cap_ref_stripe_lock(const NevaObject* obj) {
    uintptr_t h = ((uintptr_t)obj >> 6) ^ ((uintptr_t)obj >> 12);
    return &g_cap_ref_stripes[h & (CAP_REF_LOCK_STRIPES - 1U)].lock;
}

SpinLock* cap_table_lookup_stripe_lock(const NevaThread* owner) {
    uintptr_t h = ((uintptr_t)owner >> 6) ^ ((uintptr_t)owner >> 12);
    return &g_cap_table_lookup_stripes[h & (CAP_REF_LOCK_STRIPES - 1U)].lock;
}

ProcessHandleTable* cap_table_pin(NevaThread* owner) {
    if (!owner) return NULL;
    SpinLock* stripe = cap_table_lookup_stripe_lock(owner);
    uint64_t irq_state = spinlock_acquire_irqsave(stripe);
    HandleEntry* entries = __atomic_load_n(&owner->handles, __ATOMIC_ACQUIRE);
    ProcessHandleTable* table = cap_table_from_entries(entries);
    if (table) cap_table_acquire(table);
    spinlock_release(stripe);
    spinlock_irq_restore(irq_state);
    return table;
}

void capref_link_locked(NevaObject* obj, NevaThread* holder, uint32_t slot,
                        HandleEntry* entry, CapRef* host_node) {
#ifdef NEVA_HOST_TEST
    CapRef* ref = host_node;
    entry->cap_ref = ref;
    ref->slot = slot;
#else
    (void)slot;
    (void)host_node;
    CapRef* ref = &entry->cap_ref;
#endif
    SpinLock* stripe = cap_ref_stripe_lock(obj);
    spinlock_acquire(stripe);
    ref->holder = holder;
    ref->prev = NULL;
    ref->next = obj->cap_refs;
    if (obj->cap_refs) obj->cap_refs->prev = ref;
    obj->cap_refs = ref;
    spinlock_release(stripe);
}

CapRef* capref_unlink_locked(NevaObject* obj, HandleEntry* entry) {
#ifdef NEVA_HOST_TEST
    CapRef* ref = entry->cap_ref;
    entry->cap_ref = NULL;
    if (!ref) return NULL;
#else
    CapRef* ref = &entry->cap_ref;
#endif
    SpinLock* stripe = cap_ref_stripe_lock(obj);
    spinlock_acquire(stripe);
    if (ref->prev) {
        ref->prev->next = ref->next;
    } else if (obj->cap_refs == ref) {
        obj->cap_refs = ref->next;
    }
    if (ref->next) ref->next->prev = ref->prev;
    ref->prev = NULL;
    ref->next = NULL;
    ref->holder = NULL;
    spinlock_release(stripe);
#ifdef NEVA_HOST_TEST
    return ref;
#else
    return NULL;
#endif
}

void capref_move_locked(NevaObject* obj, HandleEntry* src_entry,
                        NevaThread* dst_holder, uint32_t dst_slot,
                        HandleEntry* dst_entry) {
    SpinLock* stripe = cap_ref_stripe_lock(obj);
    spinlock_acquire(stripe);
#ifdef NEVA_HOST_TEST
    CapRef* ref = src_entry->cap_ref;
    src_entry->cap_ref = NULL;
    dst_entry->cap_ref = ref;
    if (ref) {
        ref->holder = dst_holder;
        ref->slot = dst_slot;
    }
#else
    (void)dst_slot;
    CapRef* src_ref = &src_entry->cap_ref;
    if (src_ref->prev) {
        src_ref->prev->next = src_ref->next;
    } else if (obj->cap_refs == src_ref) {
        obj->cap_refs = src_ref->next;
    }
    if (src_ref->next) src_ref->next->prev = src_ref->prev;
    src_ref->prev = NULL;
    src_ref->next = NULL;
    src_ref->holder = NULL;

    CapRef* dst_ref = &dst_entry->cap_ref;
    dst_ref->holder = dst_holder;
    dst_ref->prev = NULL;
    dst_ref->next = obj->cap_refs;
    if (obj->cap_refs) obj->cap_refs->prev = dst_ref;
    obj->cap_refs = dst_ref;
#endif
    spinlock_release(stripe);
}

neva_handle_t cap_global_register_locked(NevaObject* obj) {
    for (uint32_t attempts = 0; attempts < CAP_MAX_GLOBAL_HANDLES - 1;
         attempts++) {
        neva_handle_t h = next_free;
        next_free++;
        if (next_free >= CAP_MAX_GLOBAL_HANDLES) next_free = 1;
        if (handle_table[h]) continue;

        handle_table[h] = obj;
        cap_object_inc_ref(obj);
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
    return cap_object_drop_atomic(obj);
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
    if (obj) cap_object_inc_ref(obj);
    cap_unlock(irq_state);
    return obj;
}

NevaObject* object_acquire(NevaObject* obj) {
    if (!obj) return NULL;
    cap_object_inc_ref(obj);
    return obj;
}

void object_release(NevaObject* obj) {
    if (!obj) return;
    NevaObject* destroy = cap_object_drop_atomic(obj);
    cap_object_destroy(destroy);
}

void handle_release(neva_handle_t handle) {
    if (handle == NEVA_INVALID_HANDLE || handle >= CAP_MAX_GLOBAL_HANDLES) {
        return;
    }
    uint64_t irq_state = cap_lock();
    NevaObject* obj = handle_table[handle];
    handle_table[handle] = NULL;
    NevaObject* destroy = cap_object_drop_atomic(obj);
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
        cap_object_inc_ref(obj);
        handle_table[handle] = obj;
        destroy = cap_object_drop_atomic(old);
    }
    cap_unlock(irq_state);
    cap_object_destroy(destroy);
}
