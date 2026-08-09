#include "vfs.h"
#include "handle.h"
#include "object.h"
#include "vfs_user_access.h"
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

static uint64_t mountvfs_rpc_trusted(NevaObject* self, const NevaMessage* msg) {
    MountVfs* mv = (MountVfs*)self;

    switch (msg->method) {
    case VFS_RPC_OPEN:
    case VFS_RPC_OPEN_EXEC: {
        const char* path = (const char*)msg->arg0;
        const char* subpath = NULL;
        int mi = mountvfs_resolve(path, mv, &subpath);

        if (mi >= 0) {
            // Mounted path: forward to specific VFS
            NevaObject* vfs_obj = &mv->mounts[mi].vfs->base;
            NevaMessage fwd = { .method = msg->method, .arg0 = (uint64_t)subpath,
                                .arg1 = 0, .arg2 = 0 };
            return vfs_obj->vtable->rpc(vfs_obj, &fwd);
        }

        if (mi == -1) {
            // Bare name: try all mounts in order
            for (int i = 0; i < mv->mount_count; i++) {
                NevaObject* vfs_obj = &mv->mounts[i].vfs->base;
                NevaMessage fwd = { .method = msg->method, .arg0 = (uint64_t)path,
                                    .arg1 = 0, .arg2 = 0 };
                uint64_t result = vfs_obj->vtable->rpc(vfs_obj, &fwd);
                if (result != 0 && result != (uint64_t)-1) return result;
            }
        }
        return 0;
    }

    case VFS_RPC_LIST: {
        char* buf = (char*)msg->arg0;
        size_t buf_size = (size_t)msg->arg1;
        const char* list_path = (const char*)msg->arg2;

        if (list_path == NULL || list_path[0] == '\0') {
            // Root listing: synthesize directory entries from mounts + root fs
            size_t written = 0;

            // 1. Ask root mount for its top-level entries (bin, etc, ...)
            for (int i = 0; i < mv->mount_count; i++) {
                if (!mv->mounts[i].is_root) continue;
                NevaObject* vfs_obj = &mv->mounts[i].vfs->base;
                NevaMessage fwd = { .method = VFS_RPC_LIST,
                                    .arg0 = (uint64_t)buf,
                                    .arg1 = (uint64_t)buf_size,
                                    .arg2 = 0 };
                uint64_t n = vfs_obj->vtable->rpc(vfs_obj, &fwd);
                if (n > 0) written = (size_t)n;
                break;
            }

            // 2. Collect top-level components from non-root mounts
            //    e.g. "dev" -> "dev", "mnt/sd" -> "mnt", "proc" -> "proc"
            char seen[16][24];
            int seen_count = 0;

            for (int i = 0; i < mv->mount_count; i++) {
                if (mv->mounts[i].is_root) continue;
                const char* mp = mv->mounts[i].path;
                // Extract first component
                int clen = 0;
                while (mp[clen] && mp[clen] != '/' && clen < 23) clen++;
                if (clen == 0) continue;

                // Dedup against already-seen entries
                int dup = 0;
                for (int d = 0; d < seen_count; d++) {
                    if (__builtin_memcmp(seen[d], mp, (size_t)clen) == 0
                        && seen[d][clen] == '\0') {
                        dup = 1; break;
                    }
                }
                if (dup) continue;

                // Also dedup against what root mount already wrote into buf
                // (in case root mount also lists "dev" etc.)
                {
                    const char* p = buf;
                    while (p < buf + written) {
                        int elen = 0;
                        while (p + elen < buf + written && p[elen] != '\n') elen++;
                        if (elen == clen && __builtin_memcmp(p, mp, (size_t)clen) == 0) {
                            dup = 1; break;
                        }
                        p += elen + 1;
                    }
                }
                if (dup) continue;

                // Save for dedup
                for (int c = 0; c < clen; c++) seen[seen_count][c] = mp[c];
                seen[seen_count][clen] = '\0';
                seen_count++;

                // Append to buffer
                if (written + (size_t)clen + 1 > buf_size) break;
                for (int c = 0; c < clen; c++) buf[written++] = mp[c];
                buf[written++] = '\n';
            }
            if (written < buf_size) buf[written] = '\0';
            return (uint64_t)written;
        }

        // Path-based listing
        const char* subpath = NULL;
        int mi = mountvfs_resolve(list_path, mv, &subpath);

        if (mi >= 0 && !mv->mounts[mi].is_root) {
            // Resolved to a specific non-root mount — forward
            NevaObject* vfs_obj = &mv->mounts[mi].vfs->base;
            NevaMessage fwd = { .method = VFS_RPC_LIST, .arg0 = msg->arg0,
                                .arg1 = msg->arg1, .arg2 = (uint64_t)subpath };
            return vfs_obj->vtable->rpc(vfs_obj, &fwd);
        }

        // Root mount or no mount matched — try mid-path listing first
        // (e.g. "/mnt" should list sub-mounts "sd", "ext4")
        {
            const char* p = list_path;
            if (*p == '/') p++;  // skip leading /
            size_t plen = strlen(p);
            if (plen > 0) {
                size_t written = 0;
                char seen[16][24];
                int seen_count = 0;

                for (int i = 0; i < mv->mount_count; i++) {
                    if (mv->mounts[i].is_root) continue;
                    const char* mp = mv->mounts[i].path;
                    size_t mlen = (size_t)mv->mounts[i].path_len;

                    // Check if mount path starts with "p/"
                    if (mlen <= plen) continue;
                    if (mp[plen] != '/') continue;
                    if (__builtin_memcmp(mp, p, plen) != 0) continue;

                    // Extract next component after the prefix
                    const char* rest = mp + plen + 1;
                    int clen = 0;
                    while (rest[clen] && rest[clen] != '/' && clen < 23) clen++;
                    if (clen == 0) continue;

                    // Dedup
                    int dup = 0;
                    for (int d = 0; d < seen_count; d++) {
                        if (__builtin_memcmp(seen[d], rest, (size_t)clen) == 0
                            && seen[d][clen] == '\0') {
                            dup = 1; break;
                        }
                    }
                    if (dup) continue;
                    for (int c = 0; c < clen; c++) seen[seen_count][c] = rest[c];
                    seen[seen_count][clen] = '\0';
                    seen_count++;

                    if (written + (size_t)clen + 1 > buf_size) break;
                    for (int c = 0; c < clen; c++) buf[written++] = rest[c];
                    buf[written++] = '\n';
                }
                if (written > 0) {
                    if (written < buf_size) buf[written] = '\0';
                    return (uint64_t)written;
                }
            }
        }

        // Fall through to root mount if mid-path found nothing
        if (mi >= 0) {
            NevaObject* vfs_obj = &mv->mounts[mi].vfs->base;
            NevaMessage fwd = { .method = VFS_RPC_LIST, .arg0 = msg->arg0,
                                .arg1 = msg->arg1, .arg2 = (uint64_t)subpath };
            return vfs_obj->vtable->rpc(vfs_obj, &fwd);
        }
        return 0;
    }

    case VFS_RPC_CREATE:
    case VFS_RPC_UNLINK:
    case VFS_RPC_MKDIR:
    case VFS_RPC_RMDIR:
    case VFS_RPC_RENAME:
    case VFS_RPC_LINK: {
        const char* path = (const char*)msg->arg0;
        const char* subpath = NULL;
        int mi = mountvfs_resolve(path, mv, &subpath);

        if (mi >= 0) {
            // Mounted path: forward to specific VFS
            NevaObject* vfs_obj = &mv->mounts[mi].vfs->base;
            // For RENAME/LINK, also strip the mount prefix from arg1
            uint64_t fwd_arg1 = msg->arg1;
            if ((msg->method == VFS_RPC_RENAME || msg->method == VFS_RPC_LINK) && msg->arg1) {
                const char* path2 = (const char*)msg->arg1;
                const char* subpath2 = NULL;
                int mi2 = mountvfs_resolve(path2, mv, &subpath2);
                if (mi2 == mi) fwd_arg1 = (uint64_t)subpath2;
                else fwd_arg1 = (uint64_t)path2;
            }
            NevaMessage fwd = { .method = msg->method,
                                .arg0 = (uint64_t)subpath,
                                .arg1 = fwd_arg1,
                                .arg2 = 0 };
            return vfs_obj->vtable->rpc(vfs_obj, &fwd);
        }

        if (mi == -1) {
            // Bare name: try all mounts, return first success
            for (int i = 0; i < mv->mount_count; i++) {
                NevaObject* vfs_obj = &mv->mounts[i].vfs->base;
                NevaMessage fwd = { .method = msg->method,
                                    .arg0 = (uint64_t)path,
                                    .arg1 = msg->arg1, .arg2 = 0 };
                uint64_t result = vfs_obj->vtable->rpc(vfs_obj, &fwd);
                if (result != (uint64_t)-1) return result;
            }
        }
        return (uint64_t)-1;
    }
    }

    return (uint64_t)-1;
}

static uint64_t mountvfs_rpc(NevaObject* self, const NevaMessage* msg) {
    return vfs_dispatch_with_user_copy(self, msg, mountvfs_rpc_trusted);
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
    object_init_typed(&global_mountvfs.interface.base,
                      (const INevaObjectVTable*)&mountvfs_vtable,
                      NEVA_OBJECT_VFS);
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
