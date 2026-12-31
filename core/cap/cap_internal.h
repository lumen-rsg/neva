#pragma once

#include "handle.h"
#include "object.h"
#include "spinlock.h"
#include "thread.h"
#ifndef NEVA_HOST_TEST
#include "service_runtime.h"
#endif

#include <stddef.h>

#define CAP_MAX_GLOBAL_HANDLES 1024
#define PROCESS_HANDLE_SLOT_BITS 9U
#define PROCESS_HANDLE_SLOT_MASK ((1U << PROCESS_HANDLE_SLOT_BITS) - 1U)
#define PROCESS_HANDLE_GENERATION_MASK (UINT32_MAX >> PROCESS_HANDLE_SLOT_BITS)
#define PROCESS_HANDLE_BITMAP_WORDS (PROCESS_MAX_HANDLES / 64U)

#if PROCESS_MAX_HANDLES != (1U << PROCESS_HANDLE_SLOT_BITS)
#error "process handle token slot width must match PROCESS_MAX_HANDLES"
#endif

extern void* kmalloc(size_t size);
extern void kfree(void* ptr);

#define CAP_TABLE_HDR_BYTES \
    (sizeof(SpinLock) + sizeof(uint32_t) + sizeof(NevaThread*))

typedef struct ProcessHandleTable {
    SpinLock lock;
    uint32_t table_refs;
    NevaThread* owner;
    uint8_t _cache_pad[64U - CAP_TABLE_HDR_BYTES];
    uint64_t free_bitmap[PROCESS_HANDLE_BITMAP_WORDS];
    HandleEntry entries[PROCESS_MAX_HANDLES];
} ProcessHandleTable;

static inline ProcessHandleTable* cap_table_from_entries(HandleEntry* entries) {
    if (!entries) return NULL;
    return (ProcessHandleTable*)(void*)((uint8_t*)entries
                                        - offsetof(ProcessHandleTable, entries));
}

static inline int cap_table_attached_locked(const NevaThread* owner,
                                            const ProcessHandleTable* table) {
    return owner != NULL && table != NULL && owner->handles == table->entries;
}

static inline void cap_table_acquire(ProcessHandleTable* table) {
    if (table) __atomic_fetch_add(&table->table_refs, 1U, __ATOMIC_RELAXED);
}

static inline void cap_table_release(ProcessHandleTable* table) {
    if (!table) return;
    uint32_t cur = __atomic_load_n(&table->table_refs, __ATOMIC_RELAXED);
    for (;;) {
        if (cur == 0U) return;
        if (__atomic_compare_exchange_n(&table->table_refs, &cur, cur - 1U,
                                        0, __ATOMIC_RELEASE,
                                        __ATOMIC_RELAXED)) {
            if (cur == 1U) {
                __atomic_thread_fence(__ATOMIC_ACQUIRE);
                kfree(table);
            }
            return;
        }
    }
}

static inline uint64_t cap_table_lock(ProcessHandleTable* table) {
    return spinlock_acquire_irqsave(&table->lock);
}

static inline void cap_table_unlock(ProcessHandleTable* table,
                                    uint64_t irq_state) {
    spinlock_release(&table->lock);
    spinlock_irq_restore(irq_state);
}

static inline uint64_t cap_tables_lock_two(ProcessHandleTable* a,
                                           ProcessHandleTable* b) {
    if (a == b) return spinlock_acquire_irqsave(&a->lock);
    ProcessHandleTable* first = a < b ? a : b;
    ProcessHandleTable* second = a < b ? b : a;
    uint64_t irq_state = spinlock_acquire_irqsave(&first->lock);
    spinlock_acquire(&second->lock);
    return irq_state;
}

static inline void cap_tables_unlock_two(ProcessHandleTable* a,
                                         ProcessHandleTable* b,
                                         uint64_t irq_state) {
    if (a == b) {
        spinlock_release(&a->lock);
        spinlock_irq_restore(irq_state);
        return;
    }
    ProcessHandleTable* first = a < b ? a : b;
    ProcessHandleTable* second = a < b ? b : a;
    spinlock_release(&second->lock);
    spinlock_release(&first->lock);
    spinlock_irq_restore(irq_state);
}

static inline uint32_t cap_bitmap_find_free_locked(
    const ProcessHandleTable* table) {
    for (uint32_t w = 0; w < PROCESS_HANDLE_BITMAP_WORDS; w++) {
        uint64_t bits = table->free_bitmap[w];
        if (bits != 0ULL) {
            return w * 64U + (uint32_t)__builtin_ctzll(bits);
        }
    }
    return 0U;
}

static inline void cap_bitmap_mark_used_locked(ProcessHandleTable* table,
                                               uint32_t slot) {
    table->free_bitmap[slot >> 6] &= ~(1ULL << (slot & 63U));
}

static inline void cap_bitmap_mark_free_locked(ProcessHandleTable* table,
                                               uint32_t slot) {
    table->free_bitmap[slot >> 6] |= (1ULL << (slot & 63U));
}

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
    uint32_t next = (entry->generation + 1U) & PROCESS_HANDLE_GENERATION_MASK;
    __atomic_store_n(&entry->generation, next, __ATOMIC_RELEASE);
}

static inline void cap_clear_entry_locked(ProcessHandleTable* table,
                                          uint32_t slot) {
    HandleEntry* entry = &table->entries[slot];
    __atomic_store_n(&entry->obj, (NevaObject*)NULL, __ATOMIC_RELEASE);
    entry->rights = 0;
    entry->flags = 0;
    entry->domain_accounted = 0;
    cap_handle_advance_generation(entry);
    cap_bitmap_mark_free_locked(table, slot);
}

static inline void cap_object_inc_ref(NevaObject* obj) {
    __atomic_fetch_add(&obj->ref_count, 1U, __ATOMIC_RELAXED);
}

static inline NevaObject* cap_object_drop_atomic(NevaObject* obj) {
    if (!obj) return NULL;
    uint32_t cur = __atomic_load_n(&obj->ref_count, __ATOMIC_RELAXED);
    for (;;) {
        if (cur == 0U) return NULL;
        if (__atomic_compare_exchange_n(&obj->ref_count, &cur, cur - 1U,
                                        0, __ATOMIC_RELEASE,
                                        __ATOMIC_RELAXED)) {
            if (cur == 1U) {
                __atomic_thread_fence(__ATOMIC_ACQUIRE);
                return (obj->vtable && obj->vtable->destroy) ? obj : NULL;
            }
            return NULL;
        }
    }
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

SpinLock* cap_ref_stripe_lock(const NevaObject* obj);
SpinLock* cap_table_lookup_stripe_lock(const NevaThread* owner);
ProcessHandleTable* cap_table_pin(NevaThread* owner);

neva_handle_t cap_global_register_locked(NevaObject* obj);
NevaObject* cap_global_lookup_locked(neva_handle_t handle);
NevaObject* cap_object_drop_locked(NevaObject* obj);
void cap_object_destroy(NevaObject* obj);

void capref_link_locked(NevaObject* obj, NevaThread* holder, uint32_t slot,
                        HandleEntry* entry, CapRef* host_node);
CapRef* capref_unlink_locked(NevaObject* obj, HandleEntry* entry);
void capref_move_locked(NevaObject* obj, HandleEntry* src_entry,
                        NevaThread* dst_holder, uint32_t dst_slot,
                        HandleEntry* dst_entry);

uint32_t cap_rpc_method_rights(NevaObjectType type, uint32_t method);

HandleEntry* cap_entry_locked(NevaThread* t, ProcessHandleTable* table,
                              neva_handle_t handle);
neva_handle_t cap_process_register_node_locked(NevaThread* t,
                                               ProcessHandleTable* table,
                                               NevaObject* obj,
                                               uint32_t rights,
                                               uint32_t flags,
                                               uint8_t domain_accounted,
                                               CapRef* host_node);
