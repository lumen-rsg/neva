#include "procfs.h"
#include "handle.h"
#include "object.h"
#include "user_access.h"
#include "vfs_user_access.h"
#include <stddef.h>
#include <stdint.h>

extern void* kmalloc(size_t size);
extern void  kfree(void* ptr);
extern size_t strlen(const char* s);
extern int strcmp(const char* s1, const char* s2);

// Integer-to-string helper (writes into buf, returns length)
static int uitoa(uint64_t val, char* buf, int maxlen) {
    if (val == 0) { buf[0] = '0'; return 1; }
    char tmp[20];
    int len = 0;
    while (val > 0 && len < 20) {
        tmp[len++] = '0' + (char)(val % 10);
        val /= 10;
    }
    int out = 0;
    for (int i = len - 1; i >= 0 && out < maxlen; i--)
        buf[out++] = tmp[i];
    return out;
}

// ============================================================================
// Proc File Types
// ============================================================================

#define PROCFS_TYPE_UPTIME  1
#define PROCFS_TYPE_MEMINFO 2
#define PROCFS_TYPE_VERSION 3

#define PROCFS_MAX_ENTRIES 16

typedef struct {
    const char* name;
    uint32_t    type;
    int         active;
} ProcEntry;

// ============================================================================
// Proc File — synthetic readable file backed by on-demand content generation
// ============================================================================

typedef struct {
    IFile     interface;
    uint32_t  type;  // PROCFS_TYPE_*
} ProcFile;

static uint64_t procfile_rpc(NevaObject* self, const NevaMessage* msg) {
    ProcFile* pf = (ProcFile*)self;

    switch (msg->method) {
    case FILE_RPC_READ: {
        char tmp[128];
        int len = 0;

        switch (pf->type) {
        case PROCFS_TYPE_UPTIME: {
            extern uint64_t scheduler_uptime_ms(void);
            uint64_t ms = scheduler_uptime_ms();
            len = uitoa(ms, tmp, 20);
            tmp[len++] = '\n';
            break;
        }
        case PROCFS_TYPE_MEMINFO: {
            extern size_t kmalloc_get_used(void);
            extern size_t kmalloc_get_size(void);
            extern size_t pmm_free_count(void);
            extern size_t pmm_total_count(void);
            // "heap_used heap_size pmm_free pmm_total\n"
            const char* labels[] = {"heap_used:", " heap_size:", " pmm_free:", " pmm_total:"};
            size_t vals[4];
            vals[0] = kmalloc_get_used();
            vals[1] = kmalloc_get_size();
            vals[2] = pmm_free_count();
            vals[3] = pmm_total_count();
            for (int i = 0; i < 4 && len < 100; i++) {
                for (int j = 0; labels[i][j] && len < 120; j++)
                    tmp[len++] = labels[i][j];
                len += uitoa(vals[i], tmp + len, 20);
                if (i < 3) tmp[len++] = ' ';
            }
            tmp[len++] = '\n';
            break;
        }
        case PROCFS_TYPE_VERSION: {
            const char* ver = "neva 0.1.0\n";
            for (int i = 0; ver[i] && len < 30; i++)
                tmp[len++] = ver[i];
            break;
        }
        default:
            return 0;
        }

        // Copy to user buffer
        uint32_t max_size = (uint32_t)msg->arg1;
        if (max_size == 0) max_size = (uint32_t)len;
        uint32_t to_copy = ((uint32_t)len < max_size) ? (uint32_t)len : max_size;
        if (copy_to_rpc(msg, (uintptr_t)msg->arg0, tmp, to_copy) < 0) {
            return (uint64_t)-1;
        }
        return (uint64_t)to_copy;
    }
    case FILE_RPC_SIZE: {
        switch (pf->type) {
        case PROCFS_TYPE_UPTIME:  return 16;
        case PROCFS_TYPE_MEMINFO: return 80;
        case PROCFS_TYPE_VERSION: return 12;
        default: return 0;
        }
    }
    }
    return (uint64_t)-1;
}

static void procfile_destroy(NevaObject* self) {
    kfree(self);
}

static const IFileVTable procfile_vtable = {
    .base_vtable = { .rpc = procfile_rpc, .get_type = NULL, .destroy = procfile_destroy }
};

// ============================================================================
// Proc VFS — synthetic /proc filesystem
// ============================================================================

typedef struct {
    IVfs       interface;
    ProcEntry  entries[PROCFS_MAX_ENTRIES];
    int        entry_count;
} ProcVfs;

static uint64_t procfs_rpc_trusted(NevaObject* self, const NevaMessage* msg) {
    ProcVfs* pv = (ProcVfs*)self;

    switch (msg->method) {
    case VFS_RPC_OPEN: {
        const char* path = (const char*)msg->arg0;
        if (!path) return 0;

        for (int i = 0; i < pv->entry_count; i++) {
            if (!pv->entries[i].active) continue;
            if (strcmp(path, pv->entries[i].name) == 0) {
                ProcFile* pf = (ProcFile*)kmalloc(sizeof(ProcFile));
                if (!pf) return 0;
                object_init_typed(&pf->interface.base,
                                  (const INevaObjectVTable*)&procfile_vtable,
                                  NEVA_OBJECT_FILE);
                pf->type = pv->entries[i].type;
                return (uint64_t)handle_register_owned(&pf->interface.base);
            }
        }
        return 0;
    }

    case VFS_RPC_LIST: {
        char* buf = (char*)msg->arg0;
        size_t buf_size = (size_t)msg->arg1;
        size_t written = 0;

        for (int i = 0; i < pv->entry_count; i++) {
            if (!pv->entries[i].active) continue;
            size_t nlen = strlen(pv->entries[i].name);
            if (written + nlen + 1 > buf_size) break;
            for (size_t j = 0; j < nlen; j++)
                buf[written++] = pv->entries[i].name[j];
            buf[written++] = '\n';
        }
        if (written < buf_size) buf[written] = '\0';
        return (uint64_t)written;
    }

    case VFS_RPC_CREATE:  // not supported
    case VFS_RPC_UNLINK:  // not supported
        return (uint64_t)-1;
    }

    return (uint64_t)-1;
}

static uint64_t procfs_rpc(NevaObject* self, const NevaMessage* msg) {
    return vfs_dispatch_with_user_copy(self, msg, procfs_rpc_trusted);
}

// --- VTable ---

static const IVfsVTable procfs_vtable = {
    .base_vtable = { .rpc = procfs_rpc, .get_type = NULL, .destroy = NULL },
    .open = NULL,
};

// --- Public API ---

static ProcVfs global_procvfs;

IVfs* procfs_init(void) {
    for (int i = 0; i < PROCFS_MAX_ENTRIES; i++)
        global_procvfs.entries[i].active = 0;
    global_procvfs.entry_count = 0;
    object_init_typed(&global_procvfs.interface.base,
                      (const INevaObjectVTable*)&procfs_vtable,
                      NEVA_OBJECT_VFS);
    return &global_procvfs.interface;
}

int procfs_add(IVfs* procfs, const char* name, uint32_t type) {
    ProcVfs* pv = (ProcVfs*)procfs;
    if (pv->entry_count >= PROCFS_MAX_ENTRIES) return -1;

    int idx = pv->entry_count++;
    pv->entries[idx].name = name;
    pv->entries[idx].type = type;
    pv->entries[idx].active = 1;
    return 0;
}
