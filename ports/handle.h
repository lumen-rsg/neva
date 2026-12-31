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
#define PROCESS_MAX_HANDLES 512

// Per-process handle table entry
typedef struct {
    NevaObject* obj;
    uint32_t rights;
    uint32_t flags;
    uint32_t generation;
    uint8_t domain_accounted;
#ifdef NEVA_HOST_TEST
    CapRef* cap_ref;
#else
    CapRef cap_ref;
#endif
} HandleEntry;

typedef struct {
    neva_handle_t source_handle;
    NevaObject* pinned_object;
    uint32_t requested_rights;
    uint32_t handle_flags;
    uint8_t move;
} SpawnHandleTransfer;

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
neva_handle_t process_handle_register_with_flags(struct NevaThread* t,
                                                 NevaObject* obj,
                                                 uint32_t rights,
                                                 uint32_t flags);
// Process acquire functions atomically validate the token/rights and pin the
// object. The caller must pair every non-NULL result with object_release().
NevaObject*   process_handle_acquire(struct NevaThread* t,
                                     neva_handle_t handle,
                                     uint32_t required_rights,
                                     uint32_t* rights_out);
NevaObject*   process_handle_acquire_with_flags(struct NevaThread* t,
                                                neva_handle_t handle,
                                                uint32_t required_rights,
                                                uint32_t* rights_out,
                                                uint32_t* flags_out);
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
neva_handle_t process_handle_move(struct NevaThread* source,
                                  struct NevaThread* destination,
                                  neva_handle_t source_handle,
                                  uint32_t requested_rights);
int           process_handle_release(struct NevaThread* t, neva_handle_t handle);
int           process_handle_clone_all(struct NevaThread* destination,
                                       const struct NevaThread* source);
// Commit all child capabilities, source MOVE removals, and the caller's
// Process capability as one capability-lock transaction. The destination must
// be unpublished and empty. Declared transfers occupy the first child slots so
// compatibility services may explicitly request console/vfs/system as 1/2/3;
// intrinsic Process and ServiceDomain handles follow. child_handles is ordered
// as Process, ServiceDomain, then transfers for startup-page construction.
NevaStatus process_handle_commit_spawn(
    struct NevaThread* source, struct NevaThread* destination,
    NevaObject* process_object, NevaObject* domain_object,
    const SpawnHandleTransfer* transfers, uint16_t transfer_count,
    neva_handle_t* child_handles, neva_handle_t* caller_process_handle);
NevaStatus process_handle_commit_fork(
    struct NevaThread* parent, struct NevaThread* child,
    neva_handle_t child_intrinsic_handle, NevaObject* expected_parent_process,
    NevaObject* child_process, neva_handle_t* parent_process_handle);
void          process_handle_close_on_exec(struct NevaThread* t);
#ifndef NEVA_HOST_TEST
struct AddressSpace* process_handle_exec_commit(struct NevaThread* t,
                                                struct AddressSpace* new_as);
#endif
void          process_handle_release_all(struct NevaThread* t);

// Revoke a capability from other processes (0 = all other processes)
int           process_handle_revoke(struct NevaThread* caller, neva_handle_t handle, uint32_t target_pid);
