#include "vfs.h"
#include "handle.h"
#include <stddef.h>

// External kernel utilities
extern int strcmp(const char* s1, const char* s2);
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
    case 1: { // READ: arg0=buffer, arg1=max_size
        uint32_t max_size = (uint32_t)msg->arg1;
        if (max_size == 0) max_size = f->size;
        return (uint64_t)ramfile_read((IFile*)self, (char*)msg->arg0, max_size);
    }
    case 4: // SIZE: return file size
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

static uint64_t ramfs_rpc(NevaObject* self, const NevaMessage* msg) {
    (void)self;

    if (msg->method == 1) { // Method 1: OPEN
        const char* path = (const char*)msg->arg0;

        for (int i = 0; root_dir[i].name != NULL; i++) {
            if (strcmp(path, root_dir[i].name) == 0) {

                RamFile* new_file = (RamFile*)kmalloc(sizeof(RamFile));
                if (!new_file) return 0;

                object_init(&new_file->interface.base, (const INevaObjectVTable*)&ramfile_vtable);
                new_file->data = root_dir[i].content;
                new_file->size = root_dir[i].size;

                return handle_register(&new_file->interface.base);
            }
        }
        return 0;  // File not found
    }

    if (msg->method == 2) { // Method 2: LIST
        char* buf = (char*)msg->arg0;
        size_t buf_size = (size_t)msg->arg1;
        size_t written = 0;

        for (int i = 0; root_dir[i].name != NULL; i++) {
            size_t nlen = strlen(root_dir[i].name);
            if (written + nlen + 1 > buf_size) break;
            for (size_t j = 0; j < nlen; j++) buf[written++] = root_dir[i].name[j];
            buf[written++] = '\n';
        }
        if (written < buf_size) buf[written] = '\0';
        return (uint64_t)written;
    }

    return (uint64_t)-1;
}

static const IVfsVTable ramfs_vtable = {
    .base_vtable = { .rpc = ramfs_rpc, .get_type = NULL, .destroy = NULL }
};

static IVfs global_ramfs;
IVfs* ramfs_init(void) {
    object_init(&global_ramfs.base, (const INevaObjectVTable*)&ramfs_vtable);
    return &global_ramfs;
}
