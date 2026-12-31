#pragma once

#include <stdint.h>
#include <stddef.h>
#include "neva_abi.h"

struct NevaThread;

typedef enum {
    NEVA_OBJECT_UNKNOWN = 0,
    NEVA_OBJECT_CONSOLE,
    NEVA_OBJECT_IPC_CONSOLE,
    NEVA_OBJECT_VFS,
    NEVA_OBJECT_FILE,
    NEVA_OBJECT_BLOCK,
    NEVA_OBJECT_NET,
    NEVA_OBJECT_INPUT,
    NEVA_OBJECT_SYSTEM,
    NEVA_OBJECT_SHM,
    NEVA_OBJECT_FRAMEBUFFER,
    NEVA_OBJECT_DRIVER,
    NEVA_OBJECT_IPC_ENDPOINT,
    NEVA_OBJECT_CREDENTIAL,
    NEVA_OBJECT_CREDENTIAL_AUTHORITY,
    NEVA_OBJECT_EVENT = NEVA_OBJECT_TYPE_EVENT,
    NEVA_OBJECT_PROCESS = NEVA_OBJECT_TYPE_PROCESS,
    NEVA_OBJECT_PROCESS_FACTORY = NEVA_OBJECT_TYPE_PROCESS_FACTORY,
    NEVA_OBJECT_SERVICE_DOMAIN = NEVA_OBJECT_TYPE_SERVICE_DOMAIN,
    NEVA_OBJECT_SERVICE_PORT = NEVA_OBJECT_TYPE_SERVICE_PORT,
    NEVA_OBJECT_REMOTE_OBJECT = NEVA_OBJECT_TYPE_REMOTE_OBJECT,
    NEVA_OBJECT_SERVICE_BINDING = NEVA_OBJECT_TYPE_SERVICE_BINDING,
    NEVA_OBJECT_BOOT_BUNDLE = NEVA_OBJECT_TYPE_BOOT_BUNDLE,
    NEVA_OBJECT_DEVICE_CATALOG = NEVA_OBJECT_TYPE_DEVICE_CATALOG,
    NEVA_OBJECT_DEVICE = NEVA_OBJECT_TYPE_DEVICE,
    NEVA_OBJECT_IRQ = NEVA_OBJECT_TYPE_IRQ,
    NEVA_OBJECT_MMIO_REGION = NEVA_OBJECT_TYPE_MMIO_REGION,
    NEVA_OBJECT_DMA_DOMAIN = NEVA_OBJECT_TYPE_DMA_DOMAIN,
    NEVA_OBJECT_DMA_BUFFER = NEVA_OBJECT_TYPE_DMA_BUFFER,
    NEVA_OBJECT_NAMESPACE_VIEW = NEVA_OBJECT_TYPE_NAMESPACE_VIEW,
    NEVA_OBJECT_DIRECTORY = NEVA_OBJECT_TYPE_DIRECTORY,
    NEVA_OBJECT_REMOTE_FILE = NEVA_OBJECT_TYPE_REMOTE_FILE,
    NEVA_OBJECT_FILE_DESCRIPTION = NEVA_OBJECT_TYPE_FILE_DESCRIPTION,
    NEVA_OBJECT_MOUNT_PROVIDER = NEVA_OBJECT_TYPE_MOUNT_PROVIDER,
    NEVA_OBJECT_PAGER_FILE = NEVA_OBJECT_TYPE_PAGER_FILE,
    NEVA_OBJECT_VM_OBJECT = NEVA_OBJECT_TYPE_VM_OBJECT,
    NEVA_OBJECT_PAGER = NEVA_OBJECT_TYPE_PAGER,
    NEVA_OBJECT_FRAME_GRANT = NEVA_OBJECT_TYPE_FRAME_GRANT,
    NEVA_OBJECT_JOB_CONTROL = NEVA_OBJECT_TYPE_JOB_CONTROL,
    NEVA_OBJECT_PROCESS_GROUP = NEVA_OBJECT_TYPE_PROCESS_GROUP,
    NEVA_OBJECT_TTY_CONTROLLER = NEVA_OBJECT_TYPE_TTY_CONTROLLER,
    NEVA_OBJECT_PTY_MASTER = NEVA_OBJECT_TYPE_PTY_MASTER,
    NEVA_OBJECT_PTY_SLAVE = NEVA_OBJECT_TYPE_PTY_SLAVE,
    NEVA_OBJECT_BYTE_STREAM_READER = NEVA_OBJECT_TYPE_BYTE_STREAM_READER,
    NEVA_OBJECT_BYTE_STREAM_WRITER = NEVA_OBJECT_TYPE_BYTE_STREAM_WRITER,
    NEVA_OBJECT_USB_HOST = NEVA_OBJECT_TYPE_USB_HOST,
    NEVA_OBJECT_WAITSET = NEVA_OBJECT_TYPE_WAITSET,
} NevaObjectType;

_Static_assert(NEVA_OBJECT_CREDENTIAL_AUTHORITY == 14,
               "existing object type allocation changed");
_Static_assert(NEVA_OBJECT_EVENT == 15, "event object type allocation changed");
_Static_assert(NEVA_OBJECT_PROCESS == 16 && NEVA_OBJECT_BOOT_BUNDLE == 22,
               "process and boot bundle object type allocation changed");
_Static_assert(NEVA_OBJECT_DEVICE_CATALOG == 23
               && NEVA_OBJECT_DMA_BUFFER == 28,
               "device object type allocation changed");
_Static_assert(NEVA_OBJECT_NAMESPACE_VIEW == 29
               && NEVA_OBJECT_PAGER_FILE == 34,
               "filesystem object type allocation changed");
_Static_assert(NEVA_OBJECT_VM_OBJECT == 35
               && NEVA_OBJECT_FRAME_GRANT == 37,
               "VM object type allocation changed");
_Static_assert(NEVA_OBJECT_JOB_CONTROL == 38
               && NEVA_OBJECT_PROCESS_GROUP == 39,
               "job-control object type allocation changed");
_Static_assert(NEVA_OBJECT_TTY_CONTROLLER == 40
               && NEVA_OBJECT_PTY_MASTER == 41
               && NEVA_OBJECT_PTY_SLAVE == 42,
               "terminal object type allocation changed");

// 1. The universal Neva RPC Message
typedef struct {
    uint32_t method;
    uint64_t arg0;
    uint64_t arg1;
    uint64_t arg2;
    struct NevaThread* caller; // NULL for trusted kernel-internal RPCs
} NevaMessage;

_Static_assert(sizeof(NevaMessage) == 40,
               "NevaMessage layout is embedded in scheduler state");

typedef struct NevaObject NevaObject;

// Capability reference: tracks which process holds a handle to which object.
// Doubly-linked for O(1) detach. Embedded in HandleEntry in production kernels
// so capability mutations never allocate or free heap memory inside locks.
typedef struct CapRef {
    struct CapRef*     prev;
    struct CapRef*     next;
    struct NevaThread* holder;
#ifdef NEVA_HOST_TEST
    uint32_t           slot;
#endif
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
    NevaObjectType type;
    CapRef*  cap_refs;     // Linked list of capability holders (NULL = none)
};

_Static_assert(sizeof(NevaObject) == (sizeof(void*) == 8 ? 24 : 16),
               "NevaObject type tag must remain inside existing alignment");

static inline void object_init_typed(NevaObject* obj,
                                     const INevaObjectVTable* vtable,
                                     NevaObjectType type) {
    obj->vtable = vtable;
    // Constructors return an unowned object. Handle publication acquires the
    // first reference; closing the last handle therefore reaches zero.
    obj->ref_count = 0;
    obj->type = type;
    obj->cap_refs = NULL;
}

static inline void object_init(NevaObject* obj, const INevaObjectVTable* vtable) {
    object_init_typed(obj, vtable, NEVA_OBJECT_UNKNOWN);
}
