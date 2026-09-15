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
#include "service.h"
#include "job_control.h"
#include "device_abi.h"
#include "usb_abi.h"
#include "pager.h"
#ifndef NEVA_HOST_TEST
#include "service_runtime.h"
#endif

#define MAX_HANDLES 1024
#define PROCESS_HANDLE_SLOT_BITS 7U
#define PROCESS_HANDLE_SLOT_MASK ((1U << PROCESS_HANDLE_SLOT_BITS) - 1U)
#define PROCESS_HANDLE_GENERATION_MASK (UINT32_MAX >> PROCESS_HANDLE_SLOT_BITS)

#if PROCESS_MAX_HANDLES != (1U << PROCESS_HANDLE_SLOT_BITS)
#error "process handle token slot width must match PROCESS_MAX_HANDLES"
#endif

// Index 0 is reserved for NEVA_INVALID_HANDLE
static NevaObject* handle_table[MAX_HANDLES] = { 0 };
static neva_handle_t next_free = 1;
static SpinLock capability_lock = { 0 };

static NevaStatus reserve_domain_handles(NevaThread* thread, uint32_t count) {
#ifdef NEVA_HOST_TEST
    (void)thread;
    (void)count;
    return NEVA_STATUS_OK;
#else
    return service_domain_reserve_handles(thread, count);
#endif
}

static void release_domain_handles(NevaThread* thread, uint32_t count) {
#ifdef NEVA_HOST_TEST
    (void)thread;
    (void)count;
#else
    service_domain_release_handles(thread, count);
#endif
}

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
    case NEVA_OBJECT_BYTE_STREAM_READER:
        return HANDLE_RIGHT_READ;
    case NEVA_OBJECT_BYTE_STREAM_WRITER:
        return HANDLE_RIGHT_WRITE;
    case NEVA_OBJECT_CONSOLE:
    case NEVA_OBJECT_IPC_CONSOLE:
        switch (method) {
        case CONSOLE_RPC_GETC:
        case CONSOLE_RPC_GET_CURSOR:
        case CONSOLE_RPC_GET_SIZE:
        case CONSOLE_RPC_DUP_READ_EVENT:
            return HANDLE_RIGHT_READ;
        case CONSOLE_RPC_REGISTER_READ_EVENT:
            return HANDLE_RIGHT_ADMIN;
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
    case NEVA_OBJECT_PROCESS_FACTORY:
        return HANDLE_RIGHT_ADMIN;
    case NEVA_OBJECT_PROCESS:
        switch (method) {
        case PROCESS_RPC_QUERY:
        case PROCESS_RPC_QUERY_JOB_CONTROL:
        case PROCESS_RPC_DUP_EXIT_EVENT:
        case PROCESS_RPC_DUP_STATE_EVENT:
        case PROCESS_RPC_GETSID:
        case PROCESS_RPC_GETPGID:
            return HANDLE_RIGHT_INSPECT;
        case PROCESS_RPC_SIGNAL:
        case PROCESS_RPC_TERMINATE:
            return HANDLE_RIGHT_SIGNAL;
        case PROCESS_RPC_RESUME:
        case PROCESS_RPC_SETSID:
        case PROCESS_RPC_SETPGID:
        case PROCESS_RPC_DUP_GROUP:
            return HANDLE_RIGHT_ADMIN;
        default:
            return 0;
        }
    case NEVA_OBJECT_JOB_CONTROL:
        return method == JOB_CONTROL_RPC_QUERY
                || method == JOB_CONTROL_RPC_ENUMERATE
            ? HANDLE_RIGHT_INSPECT : HANDLE_RIGHT_ADMIN;
    case NEVA_OBJECT_PROCESS_GROUP:
        if (method == PROCESS_GROUP_RPC_QUERY
            || method == PROCESS_GROUP_RPC_DUP_STATE_EVENT
            || method == PROCESS_GROUP_RPC_DUP_MEMBER_PROCESS) {
            return HANDLE_RIGHT_INSPECT;
        }
        return method == PROCESS_GROUP_RPC_SIGNAL
                || method == PROCESS_GROUP_RPC_VALIDATE_SIGNAL_AUTHORITY
                || method == PROCESS_GROUP_RPC_CONTAINS_PROCESS
                || method == PROCESS_GROUP_RPC_SIGNAL_IF_MEMBER
                || method == PROCESS_GROUP_RPC_SIGNAL_IF_MEMBER_UNMASKED
                || method == PROCESS_GROUP_RPC_DUP_SESSION_LEADER
            ? HANDLE_RIGHT_SIGNAL : 0;
    case NEVA_OBJECT_SERVICE_DOMAIN:
        return method == SERVICE_DOMAIN_RPC_QUERY
                   || method == SERVICE_DOMAIN_RPC_DUP_EMPTY_EVENT
            ? HANDLE_RIGHT_INSPECT : HANDLE_RIGHT_SIGNAL;
    case NEVA_OBJECT_SERVICE_PORT:
        return method == SERVICE_PORT_RPC_QUERY ? HANDLE_RIGHT_INSPECT
                                                : HANDLE_RIGHT_ADMIN;
    case NEVA_OBJECT_REMOTE_OBJECT:
    case NEVA_OBJECT_NAMESPACE_VIEW:
    case NEVA_OBJECT_DIRECTORY:
    case NEVA_OBJECT_REMOTE_FILE:
    case NEVA_OBJECT_FILE_DESCRIPTION:
    case NEVA_OBJECT_MOUNT_PROVIDER:
    case NEVA_OBJECT_PAGER_FILE:
    case NEVA_OBJECT_TTY_CONTROLLER:
    case NEVA_OBJECT_PTY_MASTER:
    case NEVA_OBJECT_PTY_SLAVE:
        return method == REMOTE_OBJECT_RPC_SET_OPEN_FLAGS ? HANDLE_RIGHT_WRITE : HANDLE_RIGHT_INSPECT;
    case NEVA_OBJECT_VM_OBJECT:
        return method == VM_OBJECT_RPC_QUERY ? HANDLE_RIGHT_INSPECT : 0;
    case NEVA_OBJECT_PAGER:
        return method == PAGER_RPC_QUERY
                || method == PAGER_RPC_QUERY_STATS
            ? HANDLE_RIGHT_INSPECT : 0;
    case NEVA_OBJECT_FRAME_GRANT:
        if (method == FRAME_GRANT_RPC_QUERY) return HANDLE_RIGHT_INSPECT;
        if (method == FRAME_GRANT_RPC_MAP) return HANDLE_RIGHT_WRITE;
        return method == FRAME_GRANT_RPC_UNMAP ? HANDLE_RIGHT_ADMIN : 0;
    case NEVA_OBJECT_SERVICE_BINDING:
        return method == SERVICE_BINDING_RPC_QUERY ? HANDLE_RIGHT_INSPECT
                                                   : HANDLE_RIGHT_ADMIN;
    case NEVA_OBJECT_BOOT_BUNDLE:
        switch (method) {
        case BOOT_BUNDLE_RPC_OPEN_EXECUTABLE:
            return HANDLE_RIGHT_EXECUTE;
        case BOOT_BUNDLE_RPC_OPEN_MANIFEST:
            return HANDLE_RIGHT_READ;
        case BOOT_BUNDLE_RPC_LIST:
            return HANDLE_RIGHT_ENUMERATE;
        case BOOT_BUNDLE_RPC_VERIFY:
            return HANDLE_RIGHT_INSPECT;
        default:
            return 0;
        }
    case NEVA_OBJECT_DEVICE_CATALOG:
        if (method == DEVICE_CATALOG_RPC_QUERY) return HANDLE_RIGHT_INSPECT;
        if (method == DEVICE_CATALOG_RPC_LIST) return HANDLE_RIGHT_ENUMERATE;
        return HANDLE_RIGHT_ADMIN;
    case NEVA_OBJECT_DEVICE:
        return method == DEVICE_RPC_QUERY ? HANDLE_RIGHT_INSPECT
                                           : HANDLE_RIGHT_ADMIN;
    case NEVA_OBJECT_USB_HOST:
        if (method == USB_HOST_RPC_QUERY) return HANDLE_RIGHT_INSPECT;
        if (method == USB_HOST_RPC_SUBMIT) return HANDLE_RIGHT_WRITE;
        return HANDLE_RIGHT_ADMIN;
    case NEVA_OBJECT_IRQ:
        return method == IRQ_RPC_QUERY ? HANDLE_RIGHT_INSPECT
                                       : HANDLE_RIGHT_WRITE;
    case NEVA_OBJECT_MMIO_REGION:
        if (method == MMIO_RPC_QUERY) return HANDLE_RIGHT_INSPECT;
        return method == MMIO_RPC_MAP ? HANDLE_RIGHT_READ : HANDLE_RIGHT_WRITE;
    case NEVA_OBJECT_DMA_DOMAIN:
        return method == DMA_DOMAIN_RPC_QUERY ? HANDLE_RIGHT_INSPECT
                                               : HANDLE_RIGHT_ADMIN;
    case NEVA_OBJECT_DMA_BUFFER:
        if (method == DMA_BUFFER_RPC_QUERY) return HANDLE_RIGHT_INSPECT;
        if (method == DMA_BUFFER_RPC_SYNC_FOR_CPU) return HANDLE_RIGHT_READ;
        return HANDLE_RIGHT_WRITE;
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

static void capref_insert_node_locked(NevaObject* obj, CapRef* ref,
                                      NevaThread* holder, uint32_t slot,
                                      uint32_t rights) {
    ref->holder = holder;
    ref->slot = slot;
    ref->rights = rights;
    ref->next = obj->cap_refs;
    obj->cap_refs = ref;
}

static CapRef* capref_detach_locked(NevaObject* obj, NevaThread* holder,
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
    // Allocate handle table: slot 0 is invalid; slots 1..63 are available.
    HandleEntry* handles = (HandleEntry*)kmalloc(
        PROCESS_MAX_HANDLES * sizeof(HandleEntry));
    if (!handles) return -1;

    // Zero all slots
    for (int i = 0; i < PROCESS_MAX_HANDLES; i++) {
        handles[i].obj = NULL;
        handles[i].rights = 0;
        handles[i].flags = 0;
        handles[i].generation = 0;
        handles[i].domain_accounted = 0;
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
            t->handles[i].domain_accounted = 0;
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
    t->handles[h].domain_accounted = 0;
    obj->ref_count++;
    return process_handle_encode(h, t->handles[h].generation);
}

neva_handle_t process_handle_register(NevaThread* t, NevaObject* obj,
                                      uint32_t rights) {
    if (!obj) return NEVA_INVALID_HANDLE;
    int account = t && t->handles && t->service_domain;
    if (account && reserve_domain_handles(t, 1) != NEVA_STATUS_OK) {
        return NEVA_INVALID_HANDLE;
    }
    uint64_t irq_state = spinlock_acquire_irqsave(&capability_lock);
    neva_handle_t handle = process_handle_register_locked(t, obj, rights);
    if (handle != NEVA_INVALID_HANDLE && account) {
        HandleEntry* entry = process_handle_entry_locked(t, handle);
        if (entry) entry->domain_accounted = 1;
    }
    capability_unlock(irq_state);
    if (handle == NEVA_INVALID_HANDLE && account) release_domain_handles(t, 1);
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
    int account = t && t->handles && t->service_domain;
    if (account && reserve_domain_handles(t, 1) != NEVA_STATUS_OK) {
        return NEVA_INVALID_HANDLE;
    }
    uint64_t irq_state = spinlock_acquire_irqsave(&capability_lock);
    HandleEntry* entry = process_handle_entry_locked(t, src);
    if (!entry) {
        capability_unlock(irq_state);
        if (account) release_domain_handles(t, 1);
        return NEVA_INVALID_HANDLE;
    }
    // Attenuate: can only reduce rights, never add new ones
    uint32_t new_rights = entry->rights & attenuated_rights;
    neva_handle_t handle = process_handle_register_locked(t, entry->obj,
                                                           new_rights);
    if (handle != NEVA_INVALID_HANDLE && account) {
        HandleEntry* destination = process_handle_entry_locked(t, handle);
        if (destination) destination->domain_accounted = 1;
    }
    capability_unlock(irq_state);
    if (handle == NEVA_INVALID_HANDLE && account) release_domain_handles(t, 1);
    return handle;
}

neva_handle_t process_handle_transfer(NevaThread* source,
                                      NevaThread* destination,
                                      neva_handle_t source_handle,
                                      uint32_t requested_rights) {
    if (!source || !destination) {
        return NEVA_INVALID_HANDLE;
    }
    int account = destination->handles && destination->service_domain;
    if (account
        && reserve_domain_handles(destination, 1) != NEVA_STATUS_OK) {
        return NEVA_INVALID_HANDLE;
    }
    uint64_t irq_state = spinlock_acquire_irqsave(&capability_lock);
    HandleEntry* entry = process_handle_entry_locked(source, source_handle);
    if (!entry || (entry->rights & HANDLE_RIGHT_TRANSFER) == 0) {
        capability_unlock(irq_state);
        if (account) release_domain_handles(destination, 1);
        return NEVA_INVALID_HANDLE;
    }

    uint32_t transferred_rights = entry->rights & requested_rights;
    neva_handle_t handle = process_handle_register_locked(
        destination, entry->obj, transferred_rights);
    if (handle != NEVA_INVALID_HANDLE && account) {
        HandleEntry* destination_entry = process_handle_entry_locked(
            destination, handle);
        if (destination_entry) destination_entry->domain_accounted = 1;
    }
    capability_unlock(irq_state);
    if (handle == NEVA_INVALID_HANDLE && account) {
        release_domain_handles(destination, 1);
    }
    return handle;
}

NevaStatus process_handle_commit_spawn(
    NevaThread* source, NevaThread* destination, NevaObject* process_object,
    NevaObject* domain_object, const SpawnHandleTransfer* transfers,
    uint16_t transfer_count, neva_handle_t* child_handles,
    neva_handle_t* caller_process_handle) {
    if (!source || !destination || !destination->handles || !process_object
        || !domain_object || !child_handles || !caller_process_handle
        || transfer_count > NEVA_SPAWN_MAX_HANDLES
        || (transfer_count > 0 && !transfers)
        || (uint32_t)transfer_count + 3U > PROCESS_MAX_HANDLES) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    int account_caller = source->service_domain != NULL;
    if (account_caller
        && reserve_domain_handles(source, 1) != NEVA_STATUS_OK) {
        return NEVA_STATUS_QUOTA_EXCEEDED;
    }

    // COPY entries, the two intrinsic child handles, and the caller result each
    // need a tracking node. MOVE entries reuse their exact source CapRef.
    CapRef* prepared[NEVA_SPAWN_MAX_HANDLES + 3] = { 0 };
    uint32_t prepared_count = 0;
    uint32_t needed = 3;
    for (uint16_t i = 0; i < transfer_count; i++) {
        if (!transfers[i].move) needed++;
    }
    for (; prepared_count < needed; prepared_count++) {
        prepared[prepared_count] = (CapRef*)kmalloc(sizeof(CapRef));
        if (!prepared[prepared_count]) {
            for (uint32_t j = 0; j < prepared_count; j++) kfree(prepared[j]);
            if (account_caller) release_domain_handles(source, 1);
            return NEVA_STATUS_NO_MEMORY;
        }
    }

    uint64_t irq_state = spinlock_acquire_irqsave(&capability_lock);
    if (destination->handle_count != 1) {
        capability_unlock(irq_state);
        for (uint32_t i = 0; i < prepared_count; i++) kfree(prepared[i]);
        if (account_caller) release_domain_handles(source, 1);
        return NEVA_STATUS_BAD_STATE;
    }

    uint32_t caller_slot = 0;
    for (uint32_t slot = 1; slot < source->handle_count; slot++) {
        if (!source->handles[slot].obj) {
            caller_slot = slot;
            break;
        }
    }
    if (caller_slot == 0) {
        for (uint16_t i = 0; i < transfer_count; i++) {
            if (!transfers[i].move) continue;
            HandleEntry* moved = process_handle_entry_locked(
                source, transfers[i].source_handle);
            if (moved) {
                caller_slot = process_handle_slot(transfers[i].source_handle);
                break;
            }
        }
    }
    if (caller_slot == 0) {
        if (source->handle_count >= PROCESS_MAX_HANDLES) {
            capability_unlock(irq_state);
            for (uint32_t i = 0; i < prepared_count; i++) kfree(prepared[i]);
            if (account_caller) release_domain_handles(source, 1);
            return NEVA_STATUS_LIMIT_REACHED;
        }
        caller_slot = source->handle_count;
    }

    for (uint16_t i = 0; i < transfer_count; i++) {
        const SpawnHandleTransfer* transfer = &transfers[i];
        HandleEntry* entry = process_handle_entry_locked(
            source, transfer->source_handle);
        if (!entry || entry->obj != transfer->pinned_object
            || transfer->requested_rights == 0
            || (transfer->requested_rights & ~entry->rights) != 0
            || (entry->rights & HANDLE_RIGHT_TRANSFER) == 0
            || entry->flags != transfer->handle_flags) {
            capability_unlock(irq_state);
            for (uint32_t j = 0; j < prepared_count; j++) kfree(prepared[j]);
            if (account_caller) release_domain_handles(source, 1);
            return entry ? NEVA_STATUS_ACCESS_DENIED : NEVA_STATUS_STALE;
        }
    }

    uint32_t node_index = 0;
    uint32_t moved_accounted = 0;
    for (uint16_t i = 0; i < transfer_count; i++) {
        const SpawnHandleTransfer* transfer = &transfers[i];
        uint32_t source_slot = process_handle_slot(transfer->source_handle);
        HandleEntry* source_entry = &source->handles[source_slot];
        uint32_t destination_slot = destination->handle_count++;
        HandleEntry* destination_entry = &destination->handles[destination_slot];
        CapRef* ref = NULL;
        if (transfer->move) {
            ref = capref_detach_locked(source_entry->obj, source, source_slot);
            moved_accounted += source_entry->domain_accounted;
            source_entry->obj = NULL;
            source_entry->rights = 0;
            source_entry->flags = 0;
            source_entry->domain_accounted = 0;
            process_handle_advance_generation(source_entry);
        } else {
            ref = prepared[node_index++];
            transfer->pinned_object->ref_count++;
        }
        capref_insert_node_locked(transfer->pinned_object, ref, destination,
                                  destination_slot,
                                  transfer->requested_rights);
        destination_entry->obj = transfer->pinned_object;
        destination_entry->rights = transfer->requested_rights;
        destination_entry->flags = transfer->handle_flags;
        destination_entry->domain_accounted = 0;
        child_handles[i + 2U] = process_handle_encode(
            destination_slot, destination_entry->generation);
    }

    NevaObject* intrinsic[2] = { process_object, domain_object };
    const uint32_t intrinsic_rights[2] = {
        HANDLE_RIGHT_RPC | HANDLE_RIGHT_SIGNAL | HANDLE_RIGHT_INSPECT
            | HANDLE_RIGHT_ADMIN,
        HANDLE_RIGHT_RPC | HANDLE_RIGHT_SIGNAL | HANDLE_RIGHT_INSPECT
            | HANDLE_RIGHT_ADMIN,
    };
    for (uint32_t i = 0; i < 2; i++) {
        uint32_t slot = destination->handle_count++;
        HandleEntry* entry = &destination->handles[slot];
        capref_insert_node_locked(intrinsic[i], prepared[node_index++],
                                  destination, slot, intrinsic_rights[i]);
        entry->obj = intrinsic[i];
        entry->rights = intrinsic_rights[i];
        entry->flags = 0;
        entry->domain_accounted = 0;
        intrinsic[i]->ref_count++;
        child_handles[i] = process_handle_encode(slot, entry->generation);
    }

    if (caller_slot == source->handle_count) source->handle_count++;
    HandleEntry* caller_entry = &source->handles[caller_slot];
    uint32_t caller_rights = HANDLE_RIGHT_RPC | HANDLE_RIGHT_SIGNAL
        | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_ADMIN | HANDLE_RIGHT_TRANSFER;
    capref_insert_node_locked(process_object, prepared[node_index++], source,
                              caller_slot, caller_rights);
    caller_entry->obj = process_object;
    caller_entry->rights = caller_rights;
    caller_entry->flags = 0;
    caller_entry->domain_accounted = (uint8_t)account_caller;
    process_object->ref_count++;
    *caller_process_handle = process_handle_encode(caller_slot,
                                                    caller_entry->generation);
    capability_unlock(irq_state);
    if (moved_accounted) release_domain_handles(source, moved_accounted);

    // Every prepared node is consumed by a published capability.
    return node_index == prepared_count ? NEVA_STATUS_OK
                                        : NEVA_STATUS_BAD_STATE;
}

NevaStatus process_handle_commit_fork(
    NevaThread* parent, NevaThread* child, neva_handle_t child_intrinsic_handle,
    NevaObject* expected_parent_process, NevaObject* child_process,
    neva_handle_t* parent_process_handle) {
    if (!parent || !child || !expected_parent_process || !child_process
        || !parent_process_handle) return NEVA_STATUS_INVALID_ARGUMENT;
    int account_parent = parent->service_domain != NULL;
    if (account_parent
        && reserve_domain_handles(parent, 1) != NEVA_STATUS_OK) {
        return NEVA_STATUS_QUOTA_EXCEEDED;
    }
    CapRef* parent_ref = (CapRef*)kmalloc(sizeof(*parent_ref));
    if (!parent_ref) {
        if (account_parent) release_domain_handles(parent, 1);
        return NEVA_STATUS_NO_MEMORY;
    }
    uint64_t irq_state = spinlock_acquire_irqsave(&capability_lock);
    HandleEntry* child_entry = process_handle_entry_locked(
        child, child_intrinsic_handle);
    uint32_t parent_slot = 0;
    for (uint32_t slot = 1; slot < parent->handle_count; slot++) {
        if (!parent->handles[slot].obj) { parent_slot = slot; break; }
    }
    if (!parent_slot && parent->handle_count < PROCESS_MAX_HANDLES) {
        parent_slot = parent->handle_count;
    }
    if (!child_entry || child_entry->obj != expected_parent_process
        || parent_slot == 0) {
        capability_unlock(irq_state);
        kfree(parent_ref);
        if (account_parent) release_domain_handles(parent, 1);
        return child_entry ? NEVA_STATUS_LIMIT_REACHED : NEVA_STATUS_STALE;
    }
    uint32_t child_slot = process_handle_slot(child_intrinsic_handle);
    CapRef* intrinsic_ref = capref_detach_locked(
        expected_parent_process, child, child_slot);
    if (!intrinsic_ref) {
        capability_unlock(irq_state);
        kfree(parent_ref);
        if (account_parent) release_domain_handles(parent, 1);
        return NEVA_STATUS_BAD_STATE;
    }
    expected_parent_process->ref_count--;
    child_process->ref_count++;
    capref_insert_node_locked(child_process, intrinsic_ref, child, child_slot,
                              child_entry->rights);
    child_entry->obj = child_process;

    if (parent_slot == parent->handle_count) parent->handle_count++;
    HandleEntry* parent_entry = &parent->handles[parent_slot];
    uint32_t rights = HANDLE_RIGHT_RPC | HANDLE_RIGHT_SIGNAL
        | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_ADMIN | HANDLE_RIGHT_TRANSFER;
    capref_insert_node_locked(child_process, parent_ref, parent, parent_slot,
                              rights);
    parent_entry->obj = child_process;
    parent_entry->rights = rights;
    parent_entry->flags = 0;
    parent_entry->domain_accounted = (uint8_t)account_parent;
    child_process->ref_count++;
    *parent_process_handle = process_handle_encode(
        parent_slot, parent_entry->generation);
    capability_unlock(irq_state);
    return NEVA_STATUS_OK;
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
    int domain_accounted = entry->domain_accounted;
    capref_remove_locked(obj, t, slot);
    entry->obj = NULL;
    entry->rights = 0;
    entry->flags = 0;
    entry->domain_accounted = 0;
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
    if (domain_accounted) release_domain_handles(t, 1);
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
                rollback_entry->domain_accounted = 0;
            }
            destination->handle_count = 1;
            capability_unlock(irq_state);
            return -1;
        }
        destination_entry->obj = source_entry->obj;
        destination_entry->rights = source_entry->rights;
        destination_entry->flags = source_entry->flags;
        destination_entry->domain_accounted = 0;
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
    uint32_t domain_accounted_count;
} HandleCloseBatch;

static void process_handle_detach_cloexec_locked(NevaThread* t,
                                                  HandleCloseBatch* batch) {
    if (!t || !t->handles || !batch) return;

    for (uint32_t slot = 1; slot < t->handle_count; slot++) {
        HandleEntry* entry = &t->handles[slot];
        if (!entry->obj || (entry->flags & HANDLE_FLAG_CLOEXEC) == 0) continue;

        NevaObject* obj = entry->obj;
        batch->domain_accounted_count += entry->domain_accounted;
        capref_remove_locked(obj, t, slot);
        entry->obj = NULL;
        entry->rights = 0;
        entry->flags = 0;
        entry->domain_accounted = 0;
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
    if (batch->domain_accounted_count) {
        release_domain_handles(t, batch->domain_accounted_count);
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
    uint32_t domain_accounted_count = 0;
    uint64_t irq_state = spinlock_acquire_irqsave(&capability_lock);
    if (!t->handles) {
        capability_unlock(irq_state);
        return;
    }
    HandleEntry* handles = t->handles;

    for (uint32_t i = 1; i < t->handle_count; i++) {
        NevaObject* obj = handles[i].obj;
        domain_accounted_count += handles[i].domain_accounted;
        if (obj) {
            capref_remove_locked(obj, t, i);
            NevaObject* dead = object_drop_locked(obj);
            if (dead) destroy[destroy_count++] = dead;
        }
        handles[i].obj = NULL;
        handles[i].rights = 0;
        handles[i].flags = 0;
        handles[i].domain_accounted = 0;
    }
    t->handles = NULL;
    t->handle_count = 0;
    capability_unlock(irq_state);
    for (uint32_t i = 0; i < destroy_count; i++) object_destroy(destroy[i]);
    if (domain_accounted_count) {
        release_domain_handles(t, domain_accounted_count);
    }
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
            if (cur->holder->handles[cur->slot].domain_accounted) {
                release_domain_handles(cur->holder, 1);
            }
            cur->holder->handles[cur->slot].obj = NULL;
            cur->holder->handles[cur->slot].rights = 0;
            cur->holder->handles[cur->slot].flags = 0;
            cur->holder->handles[cur->slot].domain_accounted = 0;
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
