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
#include "spinlock.h"
#include "event.h"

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
static SpinLock capability_lock = { 0 };

static void capability_unlock(uint64_t irq_state) {
    spinlock_release(&capability_lock);
    spinlock_irq_restore(irq_state);
}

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

// All helpers suffixed with _locked require capability_lock to be held.
static HandleEntry* process_handle_entry_locked(NevaThread* t,
                                                 neva_handle_t handle) {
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
        return (method == VFS_RPC_OPEN || method == VFS_RPC_OPEN_EXEC
                || method == VFS_RPC_LIST)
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
    case NEVA_OBJECT_IPC_ENDPOINT:
    case NEVA_OBJECT_CREDENTIAL:
    case NEVA_OBJECT_CREDENTIAL_AUTHORITY:
    default:
        return 0;
    }
}

// Insert a CapRef tracking node for a per-process handle slot.
// The caller must not publish the handle unless this succeeds.
static int capref_insert_locked(NevaObject* obj, NevaThread* holder,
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
static void capref_remove_locked(NevaObject* obj, NevaThread* holder,
                                 uint32_t slot) {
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

static neva_handle_t handle_register_locked(NevaObject* obj) {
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

static NevaObject* object_drop_locked(NevaObject* obj) {
    if (!obj || obj->ref_count == 0) return NULL;
    obj->ref_count--;
    return obj->ref_count == 0 && obj->vtable && obj->vtable->destroy
        ? obj : NULL;
}

static void object_destroy(NevaObject* obj) {
    if (obj) obj->vtable->destroy(obj);
}

neva_handle_t handle_register(NevaObject* obj) {
    if (!obj) return NEVA_INVALID_HANDLE;
    uint64_t irq_state = spinlock_acquire_irqsave(&capability_lock);
    neva_handle_t handle = handle_register_locked(obj);
    capability_unlock(irq_state);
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
    if (handle == NEVA_INVALID_HANDLE || handle >= MAX_HANDLES) return NULL;
    uint64_t irq_state = spinlock_acquire_irqsave(&capability_lock);
    NevaObject* obj = handle_table[handle];
    if (obj) obj->ref_count++;
    capability_unlock(irq_state);
    return obj;
}

NevaObject* object_acquire(NevaObject* obj) {
    if (!obj) return NULL;
    uint64_t irq_state = spinlock_acquire_irqsave(&capability_lock);
    obj->ref_count++;
    capability_unlock(irq_state);
    return obj;
}

void object_release(NevaObject* obj) {
    if (!obj) return;
    uint64_t irq_state = spinlock_acquire_irqsave(&capability_lock);
    NevaObject* destroy = object_drop_locked(obj);
    capability_unlock(irq_state);
    object_destroy(destroy);
}

void handle_release(neva_handle_t handle) {
    if (handle == NEVA_INVALID_HANDLE || handle >= MAX_HANDLES) return;
    uint64_t irq_state = spinlock_acquire_irqsave(&capability_lock);
    NevaObject* obj = handle_table[handle];
    handle_table[handle] = NULL;
    NevaObject* destroy = object_drop_locked(obj);
    capability_unlock(irq_state);
    object_destroy(destroy);
}

// Replace the object at an existing handle slot (keeps the same handle number).
void handle_replace(neva_handle_t handle, NevaObject* obj) {
    if (handle == NEVA_INVALID_HANDLE || handle >= MAX_HANDLES || !obj) return;
    uint64_t irq_state = spinlock_acquire_irqsave(&capability_lock);
    NevaObject* old = handle_table[handle];
    NevaObject* destroy = NULL;
    if (old != obj) {
        obj->ref_count++;
        handle_table[handle] = obj;
        destroy = object_drop_locked(old);
    }
    capability_unlock(irq_state);
    object_destroy(destroy);
}

// ============================================================================
// Per-Process Handle Tables
// ============================================================================

int handle_table_init(NevaThread* t) {
    if (!t) return -1;
    // Allocate handle table: slot 0 = invalid, slots 1..31 available
    HandleEntry* handles = (HandleEntry*)kmalloc(
        PROCESS_MAX_HANDLES * sizeof(HandleEntry));
    if (!handles) return -1;

    // Zero all slots
    for (int i = 0; i < PROCESS_MAX_HANDLES; i++) {
        handles[i].obj = NULL;
        handles[i].rights = 0;
        handles[i].flags = 0;
        handles[i].generation = 0;
    }
    uint64_t irq_state = spinlock_acquire_irqsave(&capability_lock);
    t->handles = handles;
    t->handle_count = 1; // Slot 0 is reserved (invalid)
    capability_unlock(irq_state);
    return 0;
}

static neva_handle_t process_handle_register_locked(NevaThread* t,
                                                     NevaObject* obj,
                                                     uint32_t rights) {
    if (!t || !t->handles) return handle_register_locked(obj);
    // Try to recycle a freed slot before bumping handle_count
    for (uint32_t i = 1; i < t->handle_count; i++) {
        if (t->handles[i].obj == NULL) {
            if (capref_insert_locked(obj, t, i, rights) < 0) {
                return NEVA_INVALID_HANDLE;
            }
            t->handles[i].obj = obj;
            t->handles[i].rights = rights;
            t->handles[i].flags = 0;
            obj->ref_count++;
            return process_handle_encode(i, t->handles[i].generation);
        }
    }

    if (t->handle_count >= PROCESS_MAX_HANDLES) return NEVA_INVALID_HANDLE;

    neva_handle_t h = t->handle_count;
    if (capref_insert_locked(obj, t, h, rights) < 0) {
        return NEVA_INVALID_HANDLE;
    }
    t->handle_count++;
    t->handles[h].obj = obj;
    t->handles[h].rights = rights;
    t->handles[h].flags = 0;
    obj->ref_count++;
    return process_handle_encode(h, t->handles[h].generation);
}

neva_handle_t process_handle_register(NevaThread* t, NevaObject* obj,
                                      uint32_t rights) {
    if (!obj) return NEVA_INVALID_HANDLE;
    uint64_t irq_state = spinlock_acquire_irqsave(&capability_lock);
    neva_handle_t handle = process_handle_register_locked(t, obj, rights);
    capability_unlock(irq_state);
    return handle;
}

NevaObject* process_handle_acquire(NevaThread* t, neva_handle_t handle,
                                   uint32_t required_rights,
                                   uint32_t* rights_out) {
    uint64_t irq_state = spinlock_acquire_irqsave(&capability_lock);
    NevaObject* obj = NULL;
    uint32_t rights = HANDLE_RIGHT_ALL;
    if (!t || !t->handles) {
        if (handle != NEVA_INVALID_HANDLE && handle < MAX_HANDLES) {
            obj = handle_table[handle];
        }
    } else {
        HandleEntry* entry = process_handle_entry_locked(t, handle);
        if (entry && (entry->rights & required_rights) == required_rights) {
            obj = entry->obj;
            rights = entry->rights;
        }
    }
    if (obj) obj->ref_count++;
    if (obj && rights_out) *rights_out = rights;
    capability_unlock(irq_state);
    return obj;
}

NevaObject* process_handle_acquire_typed(NevaThread* t,
                                         neva_handle_t handle,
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

NevaObject* process_handle_acquire_rpc(NevaThread* t,
                                       neva_handle_t handle,
                                       uint32_t method,
                                       uint32_t* rights_out) {
    uint64_t irq_state = spinlock_acquire_irqsave(&capability_lock);
    HandleEntry* entry = process_handle_entry_locked(t, handle);
    NevaObject* obj = NULL;
    if (entry) {
        uint32_t required = HANDLE_RIGHT_RPC
            | rpc_method_rights(entry->obj->type, method);
        if ((entry->rights & required) == required) {
            obj = entry->obj;
            obj->ref_count++;
            if (rights_out) *rights_out = entry->rights;
        }
    }
    capability_unlock(irq_state);
    return obj;
}

int process_handle_get_rights(NevaThread* t, neva_handle_t handle,
                              uint32_t* rights_out) {
    if (!rights_out) return -1;
    uint64_t irq_state = spinlock_acquire_irqsave(&capability_lock);
    HandleEntry* entry = process_handle_entry_locked(t, handle);
    int result = -1;
    if (entry) {
        *rights_out = entry->rights;
        result = 0;
    }
    capability_unlock(irq_state);
    return result;
}

NevaStatus process_handle_get_flags(NevaThread* t, neva_handle_t handle,
                                    uint32_t* flags_out) {
    if (!flags_out) return NEVA_STATUS_INVALID_ARGUMENT;

    uint64_t irq_state = spinlock_acquire_irqsave(&capability_lock);
    HandleEntry* entry = process_handle_entry_locked(t, handle);
    if (!entry) {
        capability_unlock(irq_state);
        return NEVA_STATUS_BAD_HANDLE;
    }
    *flags_out = entry->flags;
    capability_unlock(irq_state);
    return NEVA_STATUS_OK;
}

NevaStatus process_handle_set_flags(NevaThread* t, neva_handle_t handle,
                                    uint32_t flags) {
    if ((flags & ~HANDLE_FLAGS_MASK) != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }

    uint64_t irq_state = spinlock_acquire_irqsave(&capability_lock);
    HandleEntry* entry = process_handle_entry_locked(t, handle);
    if (!entry) {
        capability_unlock(irq_state);
        return NEVA_STATUS_BAD_HANDLE;
    }
    entry->flags = flags;
    capability_unlock(irq_state);
    return NEVA_STATUS_OK;
}

int process_handle_attenuate(NevaThread* t, neva_handle_t handle,
                             uint32_t requested_rights) {
    uint64_t irq_state = spinlock_acquire_irqsave(&capability_lock);
    HandleEntry* entry = process_handle_entry_locked(t, handle);
    if (!entry) {
        capability_unlock(irq_state);
        return -1;
    }

    uint32_t slot = process_handle_slot(handle);
    entry->rights &= requested_rights;
    for (CapRef* ref = entry->obj->cap_refs; ref; ref = ref->next) {
        if (ref->holder == t && ref->slot == slot) {
            ref->rights = entry->rights;
            capability_unlock(irq_state);
            return 0;
        }
    }
    capability_unlock(irq_state);
    return -1;
}

neva_handle_t process_handle_copy(NevaThread* t, neva_handle_t src, uint32_t attenuated_rights) {
    uint64_t irq_state = spinlock_acquire_irqsave(&capability_lock);
    HandleEntry* entry = process_handle_entry_locked(t, src);
    if (!entry) {
        capability_unlock(irq_state);
        return NEVA_INVALID_HANDLE;
    }
    // Attenuate: can only reduce rights, never add new ones
    uint32_t new_rights = entry->rights & attenuated_rights;
    neva_handle_t handle = process_handle_register_locked(t, entry->obj,
                                                           new_rights);
    capability_unlock(irq_state);
    return handle;
}

neva_handle_t process_handle_transfer(NevaThread* source,
                                      NevaThread* destination,
                                      neva_handle_t source_handle,
                                      uint32_t requested_rights) {
    if (!source || !destination) {
        return NEVA_INVALID_HANDLE;
    }
    uint64_t irq_state = spinlock_acquire_irqsave(&capability_lock);
    HandleEntry* entry = process_handle_entry_locked(source, source_handle);
    if (!entry || (entry->rights & HANDLE_RIGHT_TRANSFER) == 0) {
        capability_unlock(irq_state);
        return NEVA_INVALID_HANDLE;
    }

    uint32_t transferred_rights = entry->rights & requested_rights;
    neva_handle_t handle = process_handle_register_locked(
        destination, entry->obj, transferred_rights);
    capability_unlock(irq_state);
    return handle;
}

int process_handle_release(NevaThread* t, neva_handle_t handle) {
    uint64_t irq_state = spinlock_acquire_irqsave(&capability_lock);
    HandleEntry* entry = process_handle_entry_locked(t, handle);
    if (!entry) {
        capability_unlock(irq_state);
        return -1;
    }

    uint32_t slot = process_handle_slot(handle);
    NevaObject* obj = entry->obj;
    capref_remove_locked(obj, t, slot);
    entry->obj = NULL;
    entry->rights = 0;
    entry->flags = 0;
    process_handle_advance_generation(entry);

    int notify_event = obj->type == NEVA_OBJECT_EVENT;
    if (notify_event) obj->ref_count++; // Pin across scheduler notification.
    NevaObject* destroy = object_drop_locked(obj);
    capability_unlock(irq_state);
    if (notify_event) {
        event_capability_removed((NevaEvent*)obj, t->id);
        object_release(obj);
    } else {
        object_destroy(destroy);
    }
    return 0;
}

int process_handle_clone_all(NevaThread* destination, const NevaThread* source) {
    uint64_t irq_state = spinlock_acquire_irqsave(&capability_lock);
    if (!destination || !destination->handles || !source || !source->handles
        || destination->handle_count != 1) {
        capability_unlock(irq_state);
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
            }
            destination->handle_count = 1;
            capability_unlock(irq_state);
            return -1;
        }
        destination_entry->obj = source_entry->obj;
        destination_entry->rights = source_entry->rights;
        destination_entry->flags = source_entry->flags;
        destination_entry->obj->ref_count++;
    }
    capability_unlock(irq_state);
    return 0;
}

typedef struct {
    NevaObject* destroy[PROCESS_MAX_HANDLES - 1];
    NevaEvent* notify[PROCESS_MAX_HANDLES - 1];
    uint32_t destroy_count;
    uint32_t notify_count;
} HandleCloseBatch;

static void process_handle_detach_cloexec_locked(NevaThread* t,
                                                  HandleCloseBatch* batch) {
    if (!t || !t->handles || !batch) return;

    for (uint32_t slot = 1; slot < t->handle_count; slot++) {
        HandleEntry* entry = &t->handles[slot];
        if (!entry->obj || (entry->flags & HANDLE_FLAG_CLOEXEC) == 0) continue;

        NevaObject* obj = entry->obj;
        capref_remove_locked(obj, t, slot);
        entry->obj = NULL;
        entry->rights = 0;
        entry->flags = 0;
        process_handle_advance_generation(entry);

        if (obj->type == NEVA_OBJECT_EVENT) {
            // Keep the event alive while cancellation observes the detached
            // capability. The final release, including destruction, is done
            // after the capability lock is dropped.
            obj->ref_count++;
            batch->notify[batch->notify_count++] = (NevaEvent*)obj;
            (void)object_drop_locked(obj);
        } else {
            NevaObject* dead = object_drop_locked(obj);
            if (dead) batch->destroy[batch->destroy_count++] = dead;
        }
    }
}

static void process_handle_finish_close_batch(NevaThread* t,
                                               HandleCloseBatch* batch) {
    if (!t || !batch) return;
    for (uint32_t i = 0; i < batch->notify_count; i++) {
        event_capability_removed(batch->notify[i], t->id);
        object_release(&batch->notify[i]->base);
    }
    for (uint32_t i = 0; i < batch->destroy_count; i++) {
        object_destroy(batch->destroy[i]);
    }
}

void process_handle_close_on_exec(NevaThread* t) {
    if (!t) return;

    HandleCloseBatch batch = { 0 };
    uint64_t irq_state = spinlock_acquire_irqsave(&capability_lock);
    process_handle_detach_cloexec_locked(t, &batch);
    capability_unlock(irq_state);
    process_handle_finish_close_batch(t, &batch);
}

#ifndef NEVA_HOST_TEST
AddressSpace* process_handle_exec_commit(NevaThread* t, AddressSpace* new_as) {
    if (!t || !new_as) return NULL;

    HandleCloseBatch batch = { 0 };
    uint64_t irq_state = spinlock_acquire_irqsave(&capability_lock);
    process_handle_detach_cloexec_locked(t, &batch);
    AddressSpace* old_as = t->address_space;
    t->address_space = new_as;
    spinlock_release(&capability_lock);

    // Keep local IRQs masked between publishing the replacement address-space
    // pointer and loading its TTBR0. The capability lock is not held while the
    // ASID allocator runs or while object callbacks execute.
    mmu_activate_address_space(new_as);
    spinlock_irq_restore(irq_state);
    process_handle_finish_close_batch(t, &batch);
    return old_as;
}
#endif

void process_handle_release_all(NevaThread* t) {
    if (!t) return;
    NevaObject* destroy[PROCESS_MAX_HANDLES - 1] = { 0 };
    uint32_t destroy_count = 0;
    uint64_t irq_state = spinlock_acquire_irqsave(&capability_lock);
    if (!t->handles) {
        capability_unlock(irq_state);
        return;
    }
    HandleEntry* handles = t->handles;

    for (uint32_t i = 1; i < t->handle_count; i++) {
        NevaObject* obj = handles[i].obj;
        if (obj) {
            capref_remove_locked(obj, t, i);
            NevaObject* dead = object_drop_locked(obj);
            if (dead) destroy[destroy_count++] = dead;
        }
        handles[i].obj = NULL;
        handles[i].rights = 0;
        handles[i].flags = 0;
    }
    t->handles = NULL;
    t->handle_count = 0;
    capability_unlock(irq_state);
    for (uint32_t i = 0; i < destroy_count; i++) object_destroy(destroy[i]);
    kfree(handles);
}

// Revoke a capability from other processes (or all processes)
// Returns 0 on success, -1 on error
int process_handle_revoke(NevaThread* caller, neva_handle_t handle, uint32_t target_pid) {
    uint32_t revoked_holder_pids[32] = { 0 };
    uint32_t revoked_count = 0;
    uint64_t irq_state = spinlock_acquire_irqsave(&capability_lock);
    if (!caller || !caller->handles) {
        capability_unlock(irq_state);
        return -1;
    }
    HandleEntry* caller_entry = process_handle_entry_locked(caller, handle);
    if (!caller_entry) {
        capability_unlock(irq_state);
        return -1;
    }

    NevaObject* obj = caller_entry->obj;

    // Caller must have TRANSFER right to revoke
    if ((caller_entry->rights & HANDLE_RIGHT_TRANSFER) == 0) {
        capability_unlock(irq_state);
        return -1;
    }

    // Walk the CapRef list and revoke matching entries
    CapRef** pp = &obj->cap_refs;
    while (*pp) {
        CapRef* cur = *pp;
        if (cur->holder != caller
            && (target_pid == 0 || cur->holder->id == target_pid)) {
            if (obj->type == NEVA_OBJECT_EVENT) {
                int already_recorded = 0;
                for (uint32_t i = 0; i < revoked_count; i++) {
                    if (revoked_holder_pids[i] == cur->holder->id) {
                        already_recorded = 1;
                    }
                }
                if (!already_recorded && revoked_count < 32) {
                    revoked_holder_pids[revoked_count++] = cur->holder->id;
                }
            }
            // Invalidate the handle slot in the target process
            cur->holder->handles[cur->slot].obj = NULL;
            cur->holder->handles[cur->slot].rights = 0;
            cur->holder->handles[cur->slot].flags = 0;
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
    NevaObject* destroy = obj->ref_count == 0 && obj->vtable
        && obj->vtable->destroy ? obj : NULL;
    capability_unlock(irq_state);
    if (!destroy && obj->type == NEVA_OBJECT_EVENT) {
        for (uint32_t i = 0; i < revoked_count; i++) {
            event_capability_removed((NevaEvent*)obj, revoked_holder_pids[i]);
        }
    }
    object_destroy(destroy);

    return 0;
}
