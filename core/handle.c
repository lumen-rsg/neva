//
// Created by cv2 on 27.03.2026.
//

#include "handle.h"
#include "thread.h"
#include "object.h"

#define MAX_HANDLES 1024

// Index 0 is reserved for NEVA_INVALID_HANDLE
static NevaObject* handle_table[MAX_HANDLES] = { 0 };
static neva_handle_t next_free = 1;

// Forward declarations for kernel heap
extern void* kmalloc(size_t size);
extern void kfree(void* ptr);

// Insert a CapRef tracking node for a per-process handle slot.
// The caller must not publish the handle unless this succeeds.
static int capref_insert(NevaObject* obj, NevaThread* holder,
                         uint32_t slot, uint32_t rights) {
    CapRef* ref = (CapRef*)kmalloc(sizeof(CapRef));
    if (!ref) return -1;
    ref->holder = holder;
    ref->slot = slot;
    ref->rights = rights;
    ref->next = obj->cap_refs;
    obj->cap_refs = ref;
    return 0;
}

// Remove a specific CapRef from the linked list
static void capref_remove(NevaObject* obj, NevaThread* holder, uint32_t slot) {
    CapRef** pp = &obj->cap_refs;
    while (*pp) {
        CapRef* cur = *pp;
        if (cur->holder == holder && cur->slot == slot) {
            *pp = cur->next;
            kfree(cur);
            return;
        }
        pp = &cur->next;
    }
}

neva_handle_t handle_register(NevaObject* obj) {
    if (!obj || next_free >= MAX_HANDLES) return NEVA_INVALID_HANDLE;

    neva_handle_t h = next_free++;
    handle_table[h] = obj;
    // Increment the object's reference count!
    obj->ref_count++;
    return h;
}

NevaObject* handle_resolve(neva_handle_t handle) {
    if (handle == NEVA_INVALID_HANDLE || handle >= MAX_HANDLES) return 0;
    return handle_table[handle];
}

void handle_release(neva_handle_t handle) {
    if (handle == NEVA_INVALID_HANDLE || handle >= MAX_HANDLES) return;

    NevaObject* obj = handle_table[handle];
    if (obj) {
        obj->ref_count--;
        if (obj->ref_count == 0 && obj->vtable->destroy) {
            obj->vtable->destroy(obj);
        }
        handle_table[handle] = 0;
    }
}

// Replace the object at an existing handle slot (keeps the same handle number).
void handle_replace(neva_handle_t handle, NevaObject* obj) {
    if (handle == NEVA_INVALID_HANDLE || handle >= MAX_HANDLES || !obj) return;
    NevaObject* old = handle_table[handle];
    if (old) old->ref_count--;
    handle_table[handle] = obj;
    obj->ref_count++;
}

// ============================================================================
// Per-Process Handle Tables
// ============================================================================

int handle_table_init(NevaThread* t) {
    // Allocate handle table: slot 0 = invalid, slots 1..31 available
    t->handles = (HandleEntry*)kmalloc(PROCESS_MAX_HANDLES * sizeof(HandleEntry));
    if (!t->handles) return -1;

    // Zero all slots
    for (int i = 0; i < PROCESS_MAX_HANDLES; i++) {
        t->handles[i].obj = NULL;
        t->handles[i].rights = 0;
    }
    t->handle_count = 1; // Slot 0 is reserved (invalid)
    return 0;
}

neva_handle_t process_handle_register(NevaThread* t, NevaObject* obj, uint32_t rights) {
    if (!obj) return NEVA_INVALID_HANDLE;

    // Kernel thread: use global table (no rights tracking)
    if (!t || !t->handles) return handle_register(obj);

    // Try to recycle a freed slot before bumping handle_count
    for (uint32_t i = 1; i < t->handle_count; i++) {
        if (t->handles[i].obj == NULL) {
            if (capref_insert(obj, t, i, rights) < 0) {
                return NEVA_INVALID_HANDLE;
            }
            t->handles[i].obj = obj;
            t->handles[i].rights = rights;
            obj->ref_count++;
            return i;
        }
    }

    if (t->handle_count >= PROCESS_MAX_HANDLES) return NEVA_INVALID_HANDLE;

    neva_handle_t h = t->handle_count;
    if (capref_insert(obj, t, h, rights) < 0) {
        return NEVA_INVALID_HANDLE;
    }
    t->handle_count++;
    t->handles[h].obj = obj;
    t->handles[h].rights = rights;
    obj->ref_count++;
    return h;
}

NevaObject* process_handle_resolve(NevaThread* t, neva_handle_t handle, uint32_t required_rights) {
    // Kernel thread: use global table (no rights check)
    if (!t || !t->handles) return handle_resolve(handle);

    if (handle == NEVA_INVALID_HANDLE) return NULL;

    // Per-process table
    if (handle < t->handle_count && t->handles[handle].obj) {
        if ((t->handles[handle].rights & required_rights) != required_rights) return NULL;
        return t->handles[handle].obj;
    }
    return NULL;
}

int process_handle_get_rights(NevaThread* t, neva_handle_t handle,
                              uint32_t* rights_out) {
    if (!t || !t->handles || !rights_out || handle == NEVA_INVALID_HANDLE
        || handle >= t->handle_count || !t->handles[handle].obj) {
        return -1;
    }
    *rights_out = t->handles[handle].rights;
    return 0;
}

neva_handle_t process_handle_copy(NevaThread* t, neva_handle_t src, uint32_t attenuated_rights) {
    if (!t || !t->handles) return NEVA_INVALID_HANDLE;
    if (src == NEVA_INVALID_HANDLE || src >= t->handle_count) return NEVA_INVALID_HANDLE;
    if (!t->handles[src].obj) return NEVA_INVALID_HANDLE;

    // Attenuate: can only reduce rights, never add new ones
    uint32_t new_rights = t->handles[src].rights & attenuated_rights;
    return process_handle_register(t, t->handles[src].obj, new_rights);
}

neva_handle_t process_handle_transfer(NevaThread* source,
                                      NevaThread* destination,
                                      neva_handle_t source_handle,
                                      uint32_t requested_rights) {
    if (!source || !source->handles || !destination || !destination->handles) {
        return NEVA_INVALID_HANDLE;
    }
    if (source_handle == NEVA_INVALID_HANDLE
        || source_handle >= source->handle_count) {
        return NEVA_INVALID_HANDLE;
    }

    HandleEntry* entry = &source->handles[source_handle];
    if (!entry->obj || (entry->rights & HANDLE_RIGHT_TRANSFER) == 0) {
        return NEVA_INVALID_HANDLE;
    }

    uint32_t transferred_rights = entry->rights & requested_rights;
    return process_handle_register(destination, entry->obj, transferred_rights);
}

void process_handle_release_all(NevaThread* t) {
    if (!t || !t->handles) return;

    for (uint32_t i = 1; i < t->handle_count; i++) {
        NevaObject* obj = t->handles[i].obj;
        if (obj) {
            capref_remove(obj, t, i);
            obj->ref_count--;
            if (obj->ref_count == 0 && obj->vtable->destroy) {
                obj->vtable->destroy(obj);
            }
        }
    }
    kfree(t->handles);
    t->handles = NULL;
}

// Revoke a capability from other processes (or all processes)
// Returns 0 on success, -1 on error
int process_handle_revoke(NevaThread* caller, neva_handle_t handle, uint32_t target_pid) {
    if (!caller || !caller->handles) return -1;
    if (handle == NEVA_INVALID_HANDLE || handle >= caller->handle_count) return -1;

    NevaObject* obj = caller->handles[handle].obj;
    if (!obj) return -1;

    // Caller must have TRANSFER right to revoke
    if ((caller->handles[handle].rights & HANDLE_RIGHT_TRANSFER) == 0) return -1;

    // Walk the CapRef list and revoke matching entries
    CapRef** pp = &obj->cap_refs;
    while (*pp) {
        CapRef* cur = *pp;
        if (cur->holder != caller
            && (target_pid == 0 || cur->holder->id == target_pid)) {
            // Invalidate the handle slot in the target process
            cur->holder->handles[cur->slot].obj = NULL;
            cur->holder->handles[cur->slot].rights = 0;

            // Decrement ref_count
            obj->ref_count--;

            // Remove and free the CapRef node
            *pp = cur->next;
            kfree(cur);
        } else {
            pp = &cur->next;
        }
    }

    // If ref_count hit zero, destroy
    if (obj->ref_count == 0 && obj->vtable->destroy) {
        obj->vtable->destroy(obj);
    }

    return 0;
}
