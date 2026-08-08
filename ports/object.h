#pragma once

#include <stdint.h>
#include <stddef.h>

struct NevaThread;

// 1. The universal Neva RPC Message
typedef struct {
    uint32_t method;
    uint64_t arg0;
    uint64_t arg1;
    uint64_t arg2;
    struct NevaThread* caller; // NULL for trusted kernel-internal RPCs
} NevaMessage;

typedef struct NevaObject NevaObject;

// Capability reference: tracks which process holds a handle to which object
typedef struct CapRef {
    struct CapRef*     next;
    struct NevaThread* holder;
    uint32_t           slot;
    uint32_t           rights;
} CapRef;

// 2. Update the VTable to include RPC dispatch
typedef struct {
    void (*destroy)(NevaObject* self);
    const char* (*get_type)(NevaObject* self);

    // Contract: Objects can receive and respond to RPC messages
    uint64_t (*rpc)(NevaObject* self, const NevaMessage* msg);
} INevaObjectVTable;

struct NevaObject {
    const INevaObjectVTable* vtable;
    uint32_t ref_count;
    CapRef*  cap_refs;     // Linked list of capability holders (NULL = none)
};

static inline void object_init(NevaObject* obj, const INevaObjectVTable* vtable) {
    obj->vtable = vtable;
    // Constructors return an unowned object. Handle publication acquires the
    // first reference; closing the last handle therefore reaches zero.
    obj->ref_count = 0;
    obj->cap_refs = NULL;
}
