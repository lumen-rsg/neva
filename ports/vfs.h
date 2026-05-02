//
// Created by cv2 on 27.03.2026.
//

#pragma once
#include "object.h"

// --- The File Object Contract ---
typedef struct IFile IFile;
typedef struct {
    INevaObjectVTable base_vtable;
    // Methods
    int (*read)(IFile* self, char* buffer, uint32_t size);
    int (*write)(IFile* self, const char* buffer, uint32_t size);
} IFileVTable;

struct IFile {
    NevaObject base;
};

// --- The Filesystem (Provider) Contract ---
typedef struct IVfs IVfs;
typedef struct {
    INevaObjectVTable base_vtable;
    // Method: Returns a Handle ID to a new IFile object
    uint32_t (*open)(IVfs* self, const char* path);
} IVfsVTable;

struct IVfs {
    NevaObject base;
};

// --- Unified Mount VFS ---

// Initialize the unified mount VFS (static allocation).
IVfs* mountvfs_init(void);

// Add a filesystem mount point. name is a string literal (e.g., "ram", "sd").
int mountvfs_add(IVfs* mountvfs, const char* name, IVfs* vfs,
                 uint32_t vfs_handle);