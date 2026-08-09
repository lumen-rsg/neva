//
// Created by cv2 on 27.03.2026.
//

#pragma once
#include "object.h"

#define FILE_RPC_IO_MAX 4096U
#define VFS_RPC_LIST_MAX 4096U
#define VFS_RPC_PATH_MAX 512U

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

// VFS RPC method numbers (IVfs)
typedef enum {
    VFS_RPC_OPEN   = 1,  // arg0 = path -> returns file handle
    VFS_RPC_LIST   = 2,  // arg0 = buf, arg1 = size, arg2 = subpath -> bytes written
    VFS_RPC_CREATE = 3,  // arg0 = path, arg1 = mode (0 means 0644) -> handle or -1
    VFS_RPC_UNLINK = 4,  // arg0 = path -> 0 or -1
    VFS_RPC_MKDIR  = 5,  // arg0 = path -> 0 or -1
    VFS_RPC_RMDIR  = 6,  // arg0 = path -> 0 or -1
    VFS_RPC_RENAME = 7,  // arg0 = old_path, arg1 = new_path -> 0 or -1
    VFS_RPC_LINK   = 8,  // arg0 = existing_path, arg1 = new_path -> 0 or -1
    VFS_RPC_OPEN_EXEC = 9, // arg0 = path -> executable file handle or error
} VfsRpc;

// File RPC method numbers (IFile)
typedef enum {
    FILE_RPC_READ  = 1,  // arg0 = buf, arg1 = max_size -> bytes read
    FILE_RPC_WRITE = 2,  // arg0 = buf, arg1 = size -> bytes written
    FILE_RPC_CLOSE = 3,
    FILE_RPC_SIZE  = 4,  // -> file size
    FILE_RPC_SEEK  = 5,  // arg0 = position -> new position
    FILE_RPC_STAT  = 6,  // -> {mode, uid, gid, size, flags} packed
    FILE_RPC_CHMOD = 7,  // arg0 = new_mode -> 0 or -1
    FILE_RPC_CHOWN = 8,  // arg0 = uid, arg1 = gid -> 0 or -1
} FileRpc;

// --- Unified Mount VFS ---

// Initialize the unified mount VFS (static allocation).
IVfs* mountvfs_init(void);

// Add a filesystem mount point. name is a string literal (e.g., "ram", "sd").
int mountvfs_add(IVfs* mountvfs, const char* name, IVfs* vfs,
                 uint32_t vfs_handle);
