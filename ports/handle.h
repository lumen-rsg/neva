//
// Created by cv2 on 27.03.2026.
//

#pragma once
#include <stdint.h>
#include "neva_abi.h"
#include "object.h"

// A handle is an opaque integer representing an object in the kernel.
typedef uint32_t neva_handle_t;

// Per-process handle table size
#define PROCESS_MAX_HANDLES 32

// Per-process handle table entry
typedef struct {
    NevaObject* obj;
    uint32_t rights;
    uint32_t flags;
    uint32_t generation;
} HandleEntry;

// Forward declaration
struct NevaThread;
struct AddressSpace;

// Core contract: The Handle Manager maps handles to objects securely.
neva_handle_t handle_register(NevaObject* obj);
neva_handle_t handle_register_owned(NevaObject* obj);
// Acquire functions pin the returned object until object_release().
NevaObject* handle_acquire(neva_handle_t handle);
void handle_release(neva_handle_t handle);
void handle_replace(neva_handle_t handle, NevaObject* obj);
NevaObject* object_acquire(NevaObject* obj);
void object_release(NevaObject* obj);

// Per-process handle table operations.
// For kernel threads (t->handles == NULL), these fall through to the global table.
int           handle_table_init(struct NevaThread* t);
neva_handle_t process_handle_register(struct NevaThread* t, NevaObject* obj, uint32_t rights);
// Process acquire functions atomically validate the token/rights and pin the
// object. The caller must pair every non-NULL result with object_release().
NevaObject*   process_handle_acquire(struct NevaThread* t,
                                     neva_handle_t handle,
                                     uint32_t required_rights,
                                     uint32_t* rights_out);
NevaObject*   process_handle_acquire_typed(struct NevaThread* t,
                                           neva_handle_t handle,
                                           uint32_t required_rights,
                                           NevaObjectType expected_type,
                                           uint32_t* rights_out);
NevaObject*   process_handle_acquire_rpc(struct NevaThread* t,
                                         neva_handle_t handle,
                                         uint32_t method,
                                         uint32_t* rights_out);
int           process_handle_get_rights(struct NevaThread* t, neva_handle_t handle,
                                        uint32_t* rights_out);
NevaStatus    process_handle_get_flags(struct NevaThread* t,
                                       neva_handle_t handle,
                                       uint32_t* flags_out);
NevaStatus    process_handle_set_flags(struct NevaThread* t,
                                       neva_handle_t handle,
                                       uint32_t flags);
int           process_handle_attenuate(struct NevaThread* t,
                                       neva_handle_t handle,
                                       uint32_t requested_rights);
neva_handle_t process_handle_copy(struct NevaThread* t, neva_handle_t src, uint32_t attenuated_rights);
neva_handle_t process_handle_transfer(struct NevaThread* source,
                                      struct NevaThread* destination,
                                      neva_handle_t source_handle,
                                      uint32_t requested_rights);
int           process_handle_release(struct NevaThread* t, neva_handle_t handle);
int           process_handle_clone_all(struct NevaThread* destination,
                                       const struct NevaThread* source);
void          process_handle_close_on_exec(struct NevaThread* t);
#ifndef NEVA_HOST_TEST
struct AddressSpace* process_handle_exec_commit(struct NevaThread* t,
                                                struct AddressSpace* new_as);
#endif
void          process_handle_release_all(struct NevaThread* t);

// Revoke a capability from other processes (0 = all other processes)
int           process_handle_revoke(struct NevaThread* caller, neva_handle_t handle, uint32_t target_pid);
