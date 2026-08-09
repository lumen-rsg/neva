#include "vfs.h"
#include "handle.h"
#include "user_access.h"
#include "vfs_user_access.h"
#include <stddef.h>

// External kernel utilities
extern int strcmp(const char* s1, const char* s2);
extern int strncmp(const char* s1, const char* s2, size_t n);
extern size_t strlen(const char* s);
extern void* kmalloc(size_t size);
extern void  kfree(void* ptr);

typedef struct {
    IFile interface;
    const char* data;
    uint32_t size;
} RamFile;

// --- IFile Implementation ---

static int ramfile_read(IFile* self, char* buffer, uint32_t size) {
    RamFile* f = (RamFile*)self;
    uint32_t to_copy = (size < f->size) ? size : f->size;

    for (uint32_t i = 0; i < to_copy; i++) {
        buffer[i] = f->data[i];
    }
    return to_copy;
}

static void ramfile_destroy(NevaObject* self) {
    kfree(self);
}

static uint64_t ramfile_rpc(NevaObject* self, const NevaMessage* msg) {
    RamFile* f = (RamFile*)self;
    switch (msg->method) {
    case FILE_RPC_READ: {
        uint32_t max_size = (uint32_t)msg->arg1;
        if (max_size == 0) max_size = f->size;
        if (msg->caller) {
            if (max_size > FILE_RPC_IO_MAX) max_size = FILE_RPC_IO_MAX;
            uint32_t output_size = (max_size < f->size) ? max_size : f->size;
            if (!rpc_range_accessible(msg, (uintptr_t)msg->arg0, output_size, 1)) {
                return (uint64_t)-1;
            }
            char* data = (char*)kmalloc(FILE_RPC_IO_MAX);
            if (!data) return (uint64_t)-1;
            int read = ramfile_read((IFile*)self, data, max_size);
            if (read < 0
                || copy_to_rpc(msg, (uintptr_t)msg->arg0, data, (size_t)read) < 0) {
                kfree(data);
                return (uint64_t)-1;
            }
            kfree(data);
            return (uint64_t)read;
        }
        return (uint64_t)ramfile_read((IFile*)self, (char*)msg->arg0, max_size);
    }
    case FILE_RPC_SIZE:
        return f->size;
    }
    return (uint64_t)-1;
}

static const IFileVTable ramfile_vtable = {
    .base_vtable = { .rpc = ramfile_rpc, .get_type = NULL, .destroy = ramfile_destroy }
};

// --- IVfs Implementation ---

typedef struct {
    const char* name;
    const char* content;
    uint32_t    size;
} StaticFile;

// Auto-generated: includes all app ELF headers and the root_dir[] table
#include "ramfs_entries.inc"

static uint64_t ramfs_rpc_trusted(NevaObject* self, const NevaMessage* msg) {
    (void)self;

    if (msg->method == VFS_RPC_OPEN || msg->method == VFS_RPC_OPEN_EXEC) {
        const char* path = (const char*)msg->arg0;

        // Bootstrap ramfs has no inode metadata. Treat only its generated
        // application directory as executable and fail closed for data files.
        if (msg->method == VFS_RPC_OPEN_EXEC
            && (strncmp(path, "bin/", 4) != 0 || path[4] == '\0')) {
            return (uint64_t)-1;
        }

        for (int i = 0; root_dir[i].name != NULL; i++) {
            if (strcmp(path, root_dir[i].name) == 0) {

                RamFile* new_file = (RamFile*)kmalloc(sizeof(RamFile));
                if (!new_file) return 0;

                object_init_typed(&new_file->interface.base,
                                  (const INevaObjectVTable*)&ramfile_vtable,
                                  NEVA_OBJECT_FILE);
                new_file->data = root_dir[i].content;
                new_file->size = root_dir[i].size;

                return handle_register_owned(&new_file->interface.base);
            }
        }
        return 0;  // File not found
    }

    if (msg->method == VFS_RPC_LIST) {
        char* buf = (char*)msg->arg0;
        size_t buf_size = (size_t)msg->arg1;
        const char* subpath = (const char*)msg->arg2;
        size_t written = 0;

        // Collect unique components for dedup (max 32 top-level dirs/files)
        char seen[32][24];
        int seen_count = 0;

        if (subpath && subpath[0] != '\0') {
            // List children of a subdirectory (e.g. subpath="bin")
            size_t prefix_len = strlen(subpath);
            for (int i = 0; root_dir[i].name != NULL; i++) {
                const char* name = root_dir[i].name;
                // Must start with "subpath/"
                if (strncmp(name, subpath, prefix_len) != 0 || name[prefix_len] != '/')
                    continue;
                const char* rest = name + prefix_len + 1; // skip the '/'
                // Extract next component (up to '/' or end)
                int clen = 0;
                while (rest[clen] && rest[clen] != '/' && clen < 23) clen++;
                if (clen == 0) continue;
                // Dedup
                int dup = 0;
                for (int d = 0; d < seen_count; d++) {
                    if (strncmp(seen[d], rest, (size_t)clen) == 0 && seen[d][clen] == '\0') {
                        dup = 1; break;
                    }
                }
                if (dup) continue;
                if (seen_count < 32) {
                    for (int c = 0; c < clen; c++) seen[seen_count][c] = rest[c];
                    seen[seen_count][clen] = '\0';
                    seen_count++;
                }
                if (written + (size_t)clen + 1 > buf_size) break;
                for (int c = 0; c < clen; c++) buf[written++] = rest[c];
                buf[written++] = '\n';
            }
        } else {
            // List top-level entries (root listing)
            for (int i = 0; root_dir[i].name != NULL; i++) {
                const char* name = root_dir[i].name;
                // Extract first component (up to '/' or end)
                int clen = 0;
                while (name[clen] && name[clen] != '/' && clen < 23) clen++;
                if (clen == 0) continue;
                // Dedup
                int dup = 0;
                for (int d = 0; d < seen_count; d++) {
                    if (strncmp(seen[d], name, (size_t)clen) == 0 && seen[d][clen] == '\0') {
                        dup = 1; break;
                    }
                }
                if (dup) continue;
                if (seen_count < 32) {
                    for (int c = 0; c < clen; c++) seen[seen_count][c] = name[c];
                    seen[seen_count][clen] = '\0';
                    seen_count++;
                }
                if (written + (size_t)clen + 1 > buf_size) break;
                for (int c = 0; c < clen; c++) buf[written++] = name[c];
                buf[written++] = '\n';
            }
        }
        if (written < buf_size) buf[written] = '\0';
        return (uint64_t)written;
    }

    return (uint64_t)-1;
}

static uint64_t ramfs_rpc(NevaObject* self, const NevaMessage* msg) {
    return vfs_dispatch_with_user_copy(self, msg, ramfs_rpc_trusted);
}

static const IVfsVTable ramfs_vtable = {
    .base_vtable = { .rpc = ramfs_rpc, .get_type = NULL, .destroy = NULL }
};

static IVfs global_ramfs;
IVfs* ramfs_init(void) {
    object_init_typed(&global_ramfs.base,
                      (const INevaObjectVTable*)&ramfs_vtable,
                      NEVA_OBJECT_VFS);
    return &global_ramfs;
}
