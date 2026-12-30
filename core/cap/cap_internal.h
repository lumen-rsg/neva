#pragma once

#include "handle.h"
#include "object.h"
#include "spinlock.h"
#include "thread.h"
#ifndef NEVA_HOST_TEST
#include "service_runtime.h"
#endif

#define CAP_MAX_GLOBAL_HANDLES 1024
#define PROCESS_HANDLE_SLOT_BITS 9U
#define PROCESS_HANDLE_SLOT_MASK ((1U << PROCESS_HANDLE_SLOT_BITS) - 1U)
#define PROCESS_HANDLE_GENERATION_MASK (UINT32_MAX >> PROCESS_HANDLE_SLOT_BITS)

#if PROCESS_MAX_HANDLES != (1U << PROCESS_HANDLE_SLOT_BITS)
#error "process handle token slot width must match PROCESS_MAX_HANDLES"
#endif

extern void* kmalloc(size_t size);
extern void kfree(void* ptr);

static inline NevaThread* cap_owner(NevaThread* t) {
    return thread_process_leader(t);
}

static inline uint32_t cap_handle_slot(neva_handle_t handle) {
    return handle & PROCESS_HANDLE_SLOT_MASK;
}

static inline uint32_t cap_handle_generation(neva_handle_t handle) {
    return handle >> PROCESS_HANDLE_SLOT_BITS;
}

static inline neva_handle_t cap_handle_encode(uint32_t slot,
                                              uint32_t generation) {
    return (generation << PROCESS_HANDLE_SLOT_BITS) | slot;
}

static inline void cap_handle_advance_generation(HandleEntry* entry) {
    entry->generation = (entry->generation + 1U) & PROCESS_HANDLE_GENERATION_MASK;
}

static inline void cap_clear_entry_locked(HandleEntry* entry) {
    entry->obj = NULL;
    entry->rights = 0;
    entry->flags = 0;
    entry->domain_accounted = 0;
    cap_handle_advance_generation(entry);
}

static inline NevaStatus cap_reserve_domain_handles(NevaThread* thread,
                                                    uint32_t count) {
#ifdef NEVA_HOST_TEST
    (void)thread;
    (void)count;
    return NEVA_STATUS_OK;
#else
    return service_domain_reserve_handles(thread, count);
#endif
}

static inline void cap_release_domain_handles(NevaThread* thread,
                                              uint32_t count) {
#ifdef NEVA_HOST_TEST
    (void)thread;
    (void)count;
#else
    service_domain_release_handles(thread, count);
#endif
}

#ifndef NEVA_HOST_TEST
extern void service_domain_release_handles_object(NevaObject* domain_obj,
                                                  uint32_t count);
#endif

static inline void cap_release_domain_handles_object(NevaObject* domain_obj,
                                                     uint32_t count) {
#ifdef NEVA_HOST_TEST
    (void)domain_obj;
    (void)count;
#else
    service_domain_release_handles_object(domain_obj, count);
#endif
}

uint64_t cap_lock(void);
void cap_unlock(uint64_t irq_state);
void cap_lock_release_only(void);

neva_handle_t cap_global_register_locked(NevaObject* obj);
NevaObject* cap_global_lookup_locked(neva_handle_t handle);
NevaObject* cap_object_drop_locked(NevaObject* obj);
void cap_object_destroy(NevaObject* obj);

int capref_insert_locked(NevaObject* obj, NevaThread* holder,
                         uint32_t slot, uint32_t rights);
void capref_insert_node_locked(NevaObject* obj, CapRef* ref,
                               NevaThread* holder, uint32_t slot,
                               uint32_t rights);
CapRef* capref_detach_locked(NevaObject* obj, NevaThread* holder,
                             uint32_t slot);
void capref_remove_locked(NevaObject* obj, NevaThread* holder, uint32_t slot);

uint32_t cap_rpc_method_rights(NevaObjectType type, uint32_t method);

HandleEntry* cap_entry_locked(NevaThread* t, neva_handle_t handle);
neva_handle_t cap_process_register_locked(NevaThread* t, NevaObject* obj,
                                          uint32_t rights);
