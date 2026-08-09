#include "devfs.h"
#include "handle.h"
#include "nameserver.h"
#include "object.h"
#include "vfs_user_access.h"
#include <stddef.h>
#include <stdint.h>

extern void* kmalloc(size_t size);
extern size_t strlen(const char* s);
extern int strcmp(const char* s1, const char* s2);

// ============================================================================
// Device Entry
// ============================================================================

#define DEVFS_MAX_ENTRIES 16

typedef struct {
    const char* name;       // Path component under /dev/ (e.g., "console")
    const char* ns_name;    // Nameserver lookup key (e.g., "console")
    uint32_t    type;       // DEVFS_TYPE_*
    int         active;
} DevEntry;

// ============================================================================
// Device VFS
// ============================================================================

typedef struct {
    IVfs      interface;
    DevEntry  entries[DEVFS_MAX_ENTRIES];
    int       entry_count;
} DevVfs;

// --- RPC Dispatch ---

static uint64_t devfs_rpc_trusted(NevaObject* self, const NevaMessage* msg) {
    DevVfs* dv = (DevVfs*)self;

    switch (msg->method) {
    case VFS_RPC_OPEN: {
        const char* path = (const char*)msg->arg0;
        if (!path) return 0;

        // Find matching device entry
        for (int i = 0; i < dv->entry_count; i++) {
            if (!dv->entries[i].active) continue;
            if (strcmp(path, dv->entries[i].name) == 0) {
                // Look up the object in the nameserver
                uint32_t rights = 0;
                NevaObject* obj = ns_lookup(dv->entries[i].ns_name, &rights);
                if (!obj) return 0;

                // Register a new handle for this object (each open gets
                // its own handle, just like ramfs does)
                uint32_t h = handle_register(obj);
                object_release(obj);
                return (uint64_t)h;
            }
        }
        return 0;  // Device not found
    }

    case VFS_RPC_LIST: {
        char* buf = (char*)msg->arg0;
        size_t buf_size = (size_t)msg->arg1;
        size_t written = 0;

        for (int i = 0; i < dv->entry_count; i++) {
            if (!dv->entries[i].active) continue;
            size_t nlen = strlen(dv->entries[i].name);
            if (written + nlen + 1 > buf_size) break;
            for (size_t j = 0; j < nlen; j++)
                buf[written++] = dv->entries[i].name[j];
            buf[written++] = '\n';
        }
        if (written < buf_size) buf[written] = '\0';
        return (uint64_t)written;
    }

    // CREATE and UNLINK are not supported for devfs
    case VFS_RPC_CREATE:
    case VFS_RPC_UNLINK:
        return (uint64_t)-1;
    }

    return (uint64_t)-1;
}

static uint64_t devfs_rpc(NevaObject* self, const NevaMessage* msg) {
    return vfs_dispatch_with_user_copy(self, msg, devfs_rpc_trusted);
}

// --- VTable ---

static const IVfsVTable devfs_vtable = {
    .base_vtable = { .rpc = devfs_rpc, .get_type = NULL, .destroy = NULL },
    .open = NULL,
};

// --- Public API ---

static DevVfs global_devvfs;

IVfs* devfs_init(void) {
    for (int i = 0; i < DEVFS_MAX_ENTRIES; i++) {
        global_devvfs.entries[i].active = 0;
    }
    global_devvfs.entry_count = 0;
    object_init_typed(&global_devvfs.interface.base,
                      (const INevaObjectVTable*)&devfs_vtable,
                      NEVA_OBJECT_VFS);
    return &global_devvfs.interface;
}

int devfs_add(IVfs* devfs, const char* name, const char* ns_name, uint32_t type) {
    DevVfs* dv = (DevVfs*)devfs;
    if (dv->entry_count >= DEVFS_MAX_ENTRIES) return -1;

    int idx = dv->entry_count++;
    dv->entries[idx].name = name;
    dv->entries[idx].ns_name = ns_name;
    dv->entries[idx].type = type;
    dv->entries[idx].active = 1;
    return 0;
}
