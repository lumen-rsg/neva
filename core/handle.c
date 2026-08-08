//
// Created by cv2 on 27.03.2026.
//

#include "handle.h"
#include "thread.h"
#include "object.h"
#include "block.h"
#include "console.h"
#include "fb.h"
#include "input.h"
#include "net.h"
#include "system.h"
#include "vfs.h"

#define MAX_HANDLES 1024
#define PROCESS_HANDLE_SLOT_BITS 5U
#define PROCESS_HANDLE_SLOT_MASK ((1U << PROCESS_HANDLE_SLOT_BITS) - 1U)
#define PROCESS_HANDLE_GENERATION_MASK (UINT32_MAX >> PROCESS_HANDLE_SLOT_BITS)

#if PROCESS_MAX_HANDLES != (1U << PROCESS_HANDLE_SLOT_BITS)
#error "process handle token slot width must match PROCESS_MAX_HANDLES"
#endif

// Index 0 is reserved for NEVA_INVALID_HANDLE
static NevaObject* handle_table[MAX_HANDLES] = { 0 };
static neva_handle_t next_free = 1;

// Forward declarations for kernel heap
extern void* kmalloc(size_t size);
extern void kfree(void* ptr);

static uint32_t process_handle_slot(neva_handle_t handle) {
    return handle & PROCESS_HANDLE_SLOT_MASK;
}

static uint32_t process_handle_generation(neva_handle_t handle) {
    return handle >> PROCESS_HANDLE_SLOT_BITS;
}

static neva_handle_t process_handle_encode(uint32_t slot, uint32_t generation) {
    return (generation << PROCESS_HANDLE_SLOT_BITS) | slot;
}

static void process_handle_advance_generation(HandleEntry* entry) {
    entry->generation = (entry->generation + 1U) & PROCESS_HANDLE_GENERATION_MASK;
}

static HandleEntry* process_handle_entry(NevaThread* t, neva_handle_t handle) {
    if (!t || !t->handles || handle == NEVA_INVALID_HANDLE) return NULL;

    uint32_t slot = process_handle_slot(handle);
    if (slot == 0 || slot >= t->handle_count) return NULL;

    HandleEntry* entry = &t->handles[slot];
    if (!entry->obj || entry->generation != process_handle_generation(handle)) {
        return NULL;
    }
    return entry;
}

static uint32_t rpc_method_rights(NevaObjectType type, uint32_t method) {
    switch (type) {
    case NEVA_OBJECT_CONSOLE:
    case NEVA_OBJECT_IPC_CONSOLE:
        switch (method) {
        case CONSOLE_RPC_GETC:
        case CONSOLE_RPC_GET_CURSOR:
        case CONSOLE_RPC_GET_SIZE:
            return HANDLE_RIGHT_READ;
        case CONSOLE_RPC_PUTC:
        case CONSOLE_RPC_PRINT:
        case CONSOLE_RPC_SET_CURSOR:
        case CONSOLE_RPC_CLEAR:
        case CONSOLE_RPC_CLEAR_LINE:
        case CONSOLE_RPC_PUT_AT:
        case CONSOLE_RPC_SHOW_CURSOR:
            return HANDLE_RIGHT_WRITE;
        default:
            return 0;
        }
    case NEVA_OBJECT_VFS:
        return (method == VFS_RPC_OPEN || method == VFS_RPC_LIST)
            ? HANDLE_RIGHT_READ : HANDLE_RIGHT_WRITE;
    case NEVA_OBJECT_FILE:
        return (method == FILE_RPC_WRITE || method == FILE_RPC_CHMOD
                || method == FILE_RPC_CHOWN)
            ? HANDLE_RIGHT_WRITE
            : (method == FILE_RPC_CLOSE ? 0 : HANDLE_RIGHT_READ);
    case NEVA_OBJECT_BLOCK:
        return method == BLOCK_RPC_WRITE ? HANDLE_RIGHT_WRITE : HANDLE_RIGHT_READ;
    case NEVA_OBJECT_NET:
        return method == NET_RPC_SEND ? HANDLE_RIGHT_WRITE : HANDLE_RIGHT_READ;
    case NEVA_OBJECT_INPUT:
    case NEVA_OBJECT_SYSTEM:
        return HANDLE_RIGHT_READ;
    case NEVA_OBJECT_FRAMEBUFFER:
        return method == FB_RPC_FLUSH ? HANDLE_RIGHT_WRITE : HANDLE_RIGHT_READ;
    case NEVA_OBJECT_UNKNOWN:
    case NEVA_OBJECT_SHM:
    case NEVA_OBJECT_DRIVER:
    default:
        return 0;
    }
}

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
    if (!obj) return NEVA_INVALID_HANDLE;

    for (uint32_t attempts = 0; attempts < MAX_HANDLES - 1; attempts++) {
        neva_handle_t h = next_free;
        next_free++;
        if (next_free >= MAX_HANDLES) next_free = 1;
        if (handle_table[h]) continue;

        handle_table[h] = obj;
        obj->ref_count++;
        return h;
    }
    return NEVA_INVALID_HANDLE;
}

neva_handle_t handle_register_owned(NevaObject* obj) {
    neva_handle_t h = handle_register(obj);
    if (h == NEVA_INVALID_HANDLE && obj && obj->ref_count == 0
        && obj->vtable && obj->vtable->destroy) {
        obj->vtable->destroy(obj);
    }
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
        if (obj->ref_count == 0 && obj->vtable && obj->vtable->destroy) {
            obj->vtable->destroy(obj);
        }
        handle_table[handle] = 0;
    }
}

// Replace the object at an existing handle slot (keeps the same handle number).
void handle_replace(neva_handle_t handle, NevaObject* obj) {
    if (handle == NEVA_INVALID_HANDLE || handle >= MAX_HANDLES || !obj) return;
    NevaObject* old = handle_table[handle];
    if (old == obj) return;
    if (old) {
        old->ref_count--;
        if (old->ref_count == 0 && old->vtable && old->vtable->destroy) {
            old->vtable->destroy(old);
        }
    }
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
        t->handles[i].generation = 0;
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
            return process_handle_encode(i, t->handles[i].generation);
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
    return process_handle_encode(h, t->handles[h].generation);
}

NevaObject* process_handle_resolve(NevaThread* t, neva_handle_t handle, uint32_t required_rights) {
    // Kernel thread: use global table (no rights check)
    if (!t || !t->handles) return handle_resolve(handle);

    HandleEntry* entry = process_handle_entry(t, handle);
    if (!entry || (entry->rights & required_rights) != required_rights) return NULL;
    return entry->obj;
}

NevaObject* process_handle_resolve_typed(NevaThread* t,
                                         neva_handle_t handle,
                                         uint32_t required_rights,
                                         NevaObjectType expected_type) {
    NevaObject* obj = process_handle_resolve(t, handle, required_rights);
    return obj && obj->type == expected_type ? obj : NULL;
}

NevaObject* process_handle_resolve_rpc(NevaThread* t,
                                       neva_handle_t handle,
                                       uint32_t method,
                                       uint32_t* rights_out) {
    HandleEntry* entry = process_handle_entry(t, handle);
    if (!entry) return NULL;

    uint32_t required = HANDLE_RIGHT_RPC
        | rpc_method_rights(entry->obj->type, method);
    if ((entry->rights & required) != required) return NULL;
    if (rights_out) *rights_out = entry->rights;
    return entry->obj;
}

int process_handle_get_rights(NevaThread* t, neva_handle_t handle,
                              uint32_t* rights_out) {
    if (!rights_out) return -1;
    HandleEntry* entry = process_handle_entry(t, handle);
    if (!entry) return -1;
    *rights_out = entry->rights;
    return 0;
}

int process_handle_attenuate(NevaThread* t, neva_handle_t handle,
                             uint32_t requested_rights) {
    HandleEntry* entry = process_handle_entry(t, handle);
    if (!entry) return -1;

    uint32_t slot = process_handle_slot(handle);
    entry->rights &= requested_rights;
    for (CapRef* ref = entry->obj->cap_refs; ref; ref = ref->next) {
        if (ref->holder == t && ref->slot == slot) {
            ref->rights = entry->rights;
            return 0;
        }
    }
    return -1;
}

neva_handle_t process_handle_copy(NevaThread* t, neva_handle_t src, uint32_t attenuated_rights) {
    HandleEntry* entry = process_handle_entry(t, src);
    if (!entry) return NEVA_INVALID_HANDLE;

    // Attenuate: can only reduce rights, never add new ones
    uint32_t new_rights = entry->rights & attenuated_rights;
    return process_handle_register(t, entry->obj, new_rights);
}

neva_handle_t process_handle_transfer(NevaThread* source,
                                      NevaThread* destination,
                                      neva_handle_t source_handle,
                                      uint32_t requested_rights) {
    if (!source || !source->handles || !destination || !destination->handles) {
        return NEVA_INVALID_HANDLE;
    }
    HandleEntry* entry = process_handle_entry(source, source_handle);
    if (!entry || (entry->rights & HANDLE_RIGHT_TRANSFER) == 0) {
        return NEVA_INVALID_HANDLE;
    }

    uint32_t transferred_rights = entry->rights & requested_rights;
    return process_handle_register(destination, entry->obj, transferred_rights);
}

int process_handle_release(NevaThread* t, neva_handle_t handle) {
    HandleEntry* entry = process_handle_entry(t, handle);
    if (!entry) return -1;

    uint32_t slot = process_handle_slot(handle);
    NevaObject* obj = entry->obj;
    capref_remove(obj, t, slot);
    entry->obj = NULL;
    entry->rights = 0;
    process_handle_advance_generation(entry);

    obj->ref_count--;
    if (obj->ref_count == 0 && obj->vtable && obj->vtable->destroy) {
        obj->vtable->destroy(obj);
    }
    return 0;
}

int process_handle_clone_all(NevaThread* destination, const NevaThread* source) {
    if (!destination || !destination->handles || !source || !source->handles
        || destination->handle_count != 1) {
        return -1;
    }

    destination->handle_count = source->handle_count;
    for (uint32_t slot = 1; slot < source->handle_count; slot++) {
        const HandleEntry* source_entry = &source->handles[slot];
        HandleEntry* destination_entry = &destination->handles[slot];
        destination_entry->generation = source_entry->generation;
        if (!source_entry->obj) continue;

        if (capref_insert(source_entry->obj, destination, slot,
                          source_entry->rights) < 0) {
            for (uint32_t rollback = 1; rollback < slot; rollback++) {
                HandleEntry* rollback_entry = &destination->handles[rollback];
                if (!rollback_entry->obj) continue;
                capref_remove(rollback_entry->obj, destination, rollback);
                rollback_entry->obj->ref_count--;
                rollback_entry->obj = NULL;
                rollback_entry->rights = 0;
            }
            destination->handle_count = 1;
            return -1;
        }
        destination_entry->obj = source_entry->obj;
        destination_entry->rights = source_entry->rights;
        destination_entry->obj->ref_count++;
    }
    return 0;
}

void process_handle_release_all(NevaThread* t) {
    if (!t || !t->handles) return;

    for (uint32_t i = 1; i < t->handle_count; i++) {
        NevaObject* obj = t->handles[i].obj;
        if (obj) {
            capref_remove(obj, t, i);
            obj->ref_count--;
            if (obj->ref_count == 0 && obj->vtable && obj->vtable->destroy) {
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
    HandleEntry* caller_entry = process_handle_entry(caller, handle);
    if (!caller_entry) return -1;

    NevaObject* obj = caller_entry->obj;

    // Caller must have TRANSFER right to revoke
    if ((caller_entry->rights & HANDLE_RIGHT_TRANSFER) == 0) return -1;

    // Walk the CapRef list and revoke matching entries
    CapRef** pp = &obj->cap_refs;
    while (*pp) {
        CapRef* cur = *pp;
        if (cur->holder != caller
            && (target_pid == 0 || cur->holder->id == target_pid)) {
            // Invalidate the handle slot in the target process
            cur->holder->handles[cur->slot].obj = NULL;
            cur->holder->handles[cur->slot].rights = 0;
            process_handle_advance_generation(&cur->holder->handles[cur->slot]);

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
    if (obj->ref_count == 0 && obj->vtable && obj->vtable->destroy) {
        obj->vtable->destroy(obj);
    }

    return 0;
}
