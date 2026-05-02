#include "vfs.h"
#include "handle.h"
#include "object.h"
#include <stddef.h>
#include <stdint.h>

extern int strcmp(const char* s1, const char* s2);
extern size_t strlen(const char* s);

// ============================================================================
// Mount VFS — Unified virtual namespace over multiple filesystems
// ============================================================================

#define MAX_MOUNTS 12

typedef struct {
    const char*   path;       // Mount path without leading / (e.g., "bin", "dev", "mnt/sd")
    uint8_t       path_len;
    IVfs*         vfs;
    neva_handle_t vfs_handle;
    int           is_root;    // 1 = fallback mount for unmatched paths
} MountEntry;

typedef struct {
    IVfs       interface;
    MountEntry mounts[MAX_MOUNTS];
    int        mount_count;
} MountVfs;

// --- Path Resolution ---

// Resolves a path to a mount index using longest-prefix matching.
// Returns:
//   >= 0  -- matched mount index, *subpath points past the mount prefix
//   -1    -- bare name (no leading /), caller should iterate all mounts
//   -2    -- no matching mount point (no root mount either)
static int mountvfs_resolve(const char* path, const MountVfs* mv,
                             const char** subpath) {
    if (path[0] != '/') {
        *subpath = path;
        return -1;
    }

    const char* p = path + 1;  // Skip leading /
    if (*p == '\0') {
        // Path is just "/" — no specific mount
        *subpath = "";
        return -1;
    }

    // Longest-prefix match against mount paths
    int best_mount = -1;
    int best_len = 0;

    for (int i = 0; i < mv->mount_count; i++) {
        if (mv->mounts[i].is_root) continue;

        int plen = mv->mounts[i].path_len;
        if (plen == 0) continue;

        // Check if p starts with the mount path
        if (__builtin_memcmp(mv->mounts[i].path, p, (size_t)plen) == 0) {
            // Must be followed by '/' or end of string
            if (p[plen] == '/' || p[plen] == '\0') {
                if (plen > best_len) {
                    best_mount = i;
                    best_len = plen;
                }
            }
        }
    }

    if (best_mount >= 0) {
        const char* rest = p + best_len;
        if (*rest == '/') rest++;
        *subpath = rest;
        return best_mount;
    }

    // No prefix matched: fall through to root mount
    for (int i = 0; i < mv->mount_count; i++) {
        if (mv->mounts[i].is_root) {
            *subpath = p;
            return i;
        }
    }

    return -2;
}

// --- RPC Dispatch ---

static uint64_t mountvfs_rpc(NevaObject* self, const NevaMessage* msg) {
    MountVfs* mv = (MountVfs*)self;

    switch (msg->method) {
    case 1: { // OPEN(path)
        const char* path = (const char*)msg->arg0;
        const char* subpath = NULL;
        int mi = mountvfs_resolve(path, mv, &subpath);

        if (mi >= 0) {
            // Mounted path: forward to specific VFS
            NevaObject* vfs_obj = &mv->mounts[mi].vfs->base;
            NevaMessage fwd = { .method = 1, .arg0 = (uint64_t)subpath,
                                .arg1 = 0, .arg2 = 0 };
            return vfs_obj->vtable->rpc(vfs_obj, &fwd);
        }

        if (mi == -1) {
            // Bare name: try all mounts in order
            for (int i = 0; i < mv->mount_count; i++) {
                NevaObject* vfs_obj = &mv->mounts[i].vfs->base;
                NevaMessage fwd = { .method = 1, .arg0 = (uint64_t)path,
                                    .arg1 = 0, .arg2 = 0 };
                uint64_t result = vfs_obj->vtable->rpc(vfs_obj, &fwd);
                if (result != 0 && result != (uint64_t)-1) return result;
            }
        }
        return 0;
    }

    case 2: { // LIST(buf, size, [path])
        char* buf = (char*)msg->arg0;
        size_t buf_size = (size_t)msg->arg1;
        const char* list_path = (const char*)msg->arg2;

        if (list_path == NULL || list_path[0] == '\0') {
            // No path: concatenate listings from all mounts
            size_t written = 0;
            for (int i = 0; i < mv->mount_count; i++) {
                NevaObject* vfs_obj = &mv->mounts[i].vfs->base;
                NevaMessage fwd = { .method = 2,
                                    .arg0 = (uint64_t)(buf + written),
                                    .arg1 = (uint64_t)(buf_size - written),
                                    .arg2 = 0 };
                uint64_t n = vfs_obj->vtable->rpc(vfs_obj, &fwd);
                if (n > 0) written += (size_t)n;
            }
            return (uint64_t)written;
        }

        // Path-based listing: resolve mount, forward
        const char* subpath = NULL;
        int mi = mountvfs_resolve(list_path, mv, &subpath);
        if (mi < 0) return 0;

        NevaObject* vfs_obj = &mv->mounts[mi].vfs->base;
        NevaMessage fwd = { .method = 2, .arg0 = msg->arg0,
                            .arg1 = msg->arg1, .arg2 = (uint64_t)subpath };
        return vfs_obj->vtable->rpc(vfs_obj, &fwd);
    }

    case 3:   // CREATE(path)
    case 4: { // UNLINK(path)
        const char* path = (const char*)msg->arg0;
        const char* subpath = NULL;
        int mi = mountvfs_resolve(path, mv, &subpath);

        if (mi >= 0) {
            // Mounted path: forward to specific VFS
            NevaObject* vfs_obj = &mv->mounts[mi].vfs->base;
            NevaMessage fwd = { .method = msg->method,
                                .arg0 = (uint64_t)subpath,
                                .arg1 = 0, .arg2 = 0 };
            return vfs_obj->vtable->rpc(vfs_obj, &fwd);
        }

        if (mi == -1) {
            // Bare name: try all mounts, return first success
            for (int i = 0; i < mv->mount_count; i++) {
                NevaObject* vfs_obj = &mv->mounts[i].vfs->base;
                NevaMessage fwd = { .method = msg->method,
                                    .arg0 = (uint64_t)path,
                                    .arg1 = 0, .arg2 = 0 };
                uint64_t result = vfs_obj->vtable->rpc(vfs_obj, &fwd);
                if (result != (uint64_t)-1) return result;
            }
        }
        return (uint64_t)-1;
    }
    }

    return (uint64_t)-1;
}

// --- VTable ---

static const IVfsVTable mountvfs_vtable = {
    .base_vtable = { .rpc = mountvfs_rpc, .get_type = NULL, .destroy = NULL },
    .open = NULL,
};

// --- Public API ---

static MountVfs global_mountvfs;

IVfs* mountvfs_init(void) {
    for (int i = 0; i < MAX_MOUNTS; i++) {
        global_mountvfs.mounts[i].path = NULL;
        global_mountvfs.mounts[i].path_len = 0;
        global_mountvfs.mounts[i].vfs = NULL;
        global_mountvfs.mounts[i].vfs_handle = 0;
        global_mountvfs.mounts[i].is_root = 0;
    }
    global_mountvfs.mount_count = 0;
    object_init(&global_mountvfs.interface.base,
                (const INevaObjectVTable*)&mountvfs_vtable);
    return &global_mountvfs.interface;
}

int mountvfs_add(IVfs* mountvfs, const char* name, IVfs* vfs,
                 neva_handle_t vfs_handle) {
    MountVfs* mv = (MountVfs*)mountvfs;
    if (mv->mount_count >= MAX_MOUNTS) return -1;

    int idx = mv->mount_count++;
    mv->mounts[idx].path = name;
    mv->mounts[idx].path_len = (uint8_t)strlen(name);
    mv->mounts[idx].vfs = vfs;
    mv->mounts[idx].vfs_handle = vfs_handle;
    mv->mounts[idx].is_root = (name[0] == '\0') ? 1 : 0;
    return 0;
}
