//
// FAT32 Filesystem Implementation for Neva Microkernel
// Clean rewrite: unified traversal, subdirectory support, directory listing,
// 8.3 short names only, kmalloc-allocated volume, no global state.
//

#include "vfs.h"
#include "block.h"
#include "handle.h"
#include "debug.h"
#include "user_access.h"
#include "vfs_user_access.h"
#include "fs_journal.h"
#include "spinlock.h"
#include <stddef.h>
#include <stdint.h>
#include <stddef.h>

// External functions from lib.c and memory.c
extern int strcmp(const char* s1, const char* s2);
extern void* memcpy(void* dest, const void* src, size_t n);
extern void* memset(void* s, int c, size_t n);
extern size_t strlen(const char* s);
extern int strncmp(const char* s1, const char* s2, size_t n);
extern int memcmp(const void* s1, const void* s2, size_t n);
extern void* kmalloc(size_t size);
extern void kfree(void* ptr);

// Helper to access block device vtable
static inline const IBlockDeviceVTable* blk_vt(IBlockDevice* dev) {
    return (const IBlockDeviceVTable*)dev->base.vtable;
}

// ============================================================================
// FAT32 Constants
// ============================================================================

#define FAT32_ATTR_LFN      0x0F
#define FAT32_ATTR_DIR      0x10
#define FAT32_ATTR_VOL_LABEL 0x08
#define CLUSTER_EOC         0x0FFFFFF8  // End-of-chain marker
#define CLUSTER_FREE        0x00000000
#define DIR_ENTRY_FREE      0xE5
#define DIR_ENTRY_LAST      0x00
#define FAT32_JOURNAL_START 8U
#define FAT32_JOURNAL_SECTORS 24U

// ============================================================================
// FAT32 On-Disk Structures
// ============================================================================

#pragma pack(push, 1)
typedef struct {
    uint8_t  jump[3];
    char     oem_name[8];
    uint16_t bytes_per_sector;
    uint8_t  sectors_per_cluster;
    uint16_t reserved_sectors;
    uint8_t  num_fats;
    uint16_t root_entries;
    uint16_t total_sectors_16;
    uint8_t  media_type;
    uint16_t fat_size_16;
    uint16_t sectors_per_track;
    uint16_t num_heads;
    uint32_t hidden_sectors;
    uint32_t total_sectors_32;
    // FAT32 extended
    uint32_t fat_size_32;
    uint16_t ext_flags;
    uint16_t fs_version;
    uint32_t root_cluster;
    uint16_t fs_info_sector;
    uint16_t backup_boot_sector;
    uint8_t  reserved1[12];
    uint8_t  drive_number;
    uint8_t  reserved2;
    uint8_t  boot_signature;
    uint32_t volume_id;
    char     volume_label[11];
    char     fs_type[8];
} Fat32BootSector;
#pragma pack(pop)

#pragma pack(push, 1)
typedef struct {
    uint8_t  name[8];
    uint8_t  ext[3];
    uint8_t  attr;
    uint8_t  nt_reserved;
    uint8_t  create_time_tenth;
    uint16_t create_time;
    uint16_t create_date;
    uint16_t access_date;
    uint16_t first_cluster_high;
    uint16_t modify_time;
    uint16_t modify_date;
    uint16_t first_cluster_low;
    uint32_t file_size;
} Fat32DirEntry;
#pragma pack(pop)

// ============================================================================
// Volume and File Types
// ============================================================================

typedef struct Fat32Volume Fat32Volume;
typedef struct Fat32File   Fat32File;

struct Fat32Volume {
    IVfs          interface;
    IBlockDevice* dev;
    uint32_t      sectors_per_cluster;
    uint32_t      cluster_size;       // bytes
    uint32_t      fat_start_sector;
    uint32_t      data_start_sector;
    uint32_t      total_clusters;
    uint32_t      root_cluster;
    FsJournal     journal;
    SpinLock      mutation_lock;
    int           failed;
};

struct Fat32File {
    IFile         interface;
    IBlockDevice* dev;
    Fat32Volume*  volume;
    uint32_t      start_cluster;
    uint32_t      current_cluster;
    uint64_t      file_size;
    uint64_t      position;
    // On-disk directory entry position (for size updates)
    uint32_t      dir_entry_sector;
    uint32_t      dir_entry_offset;
};

// ============================================================================
// Little-Endian Helpers
// ============================================================================

static inline uint16_t rd16(const void* p) {
    const uint8_t* b = (const uint8_t*)p;
    return (uint16_t)(b[0] | (b[1] << 8));
}

static inline uint32_t rd32(const void* p) {
    const uint8_t* b = (const uint8_t*)p;
    return (uint32_t)(b[0] | (b[1] << 8) | (b[2] << 16) | (b[3] << 24));
}

static int fat32_read(IBlockDevice* dev, Fat32Volume* vol,
                      uint32_t sector, void* buffer, uint32_t count) {
    if (vol && vol->journal.active) {
        return fs_journal_read(&vol->journal, sector, buffer, count);
    }
    return blk_vt(dev)->read(dev, sector, buffer, count);
}

static int fat32_write(IBlockDevice* dev, Fat32Volume* vol,
                       uint32_t sector, const void* buffer, uint32_t count) {
    (void)dev;
    if (!vol || !vol->journal.active) return -1;
    int result = fs_journal_write(&vol->journal, sector, buffer, count);
    if (result < 0) vol->failed = 1;
    return result;
}

// ============================================================================
// Low-Level FAT32 Operations
// ============================================================================

static uint32_t cluster_to_sector(const Fat32Volume* vol, uint32_t cluster) {
    return vol->data_start_sector + (cluster - 2) * vol->sectors_per_cluster;
}

// Read a FAT entry. Returns 0 on success, -1 on error.
static int fat_read_entry(IBlockDevice* dev, const Fat32Volume* vol,
                          uint32_t cluster, uint32_t* next) {
    if (cluster < 2 || cluster >= vol->total_clusters + 2) return -1;
    uint32_t fat_sector = vol->fat_start_sector + (cluster * 4) / BLOCK_SIZE;
    uint32_t offset     = (cluster * 4) % BLOCK_SIZE;

    uint8_t buf[BLOCK_SIZE];
    if (fat32_read(dev, (Fat32Volume*)vol, fat_sector, buf, 1) < 0) return -1;

    *next = rd32(buf + offset) & 0x0FFFFFFF;
    return 0;
}

// Write a FAT entry.
static int fat_write_entry(IBlockDevice* dev, const Fat32Volume* vol,
                           uint32_t cluster, uint32_t value) {
    if (cluster < 2 || cluster >= vol->total_clusters + 2) return -1;
    uint32_t fat_sector = vol->fat_start_sector + (cluster * 4) / BLOCK_SIZE;
    uint32_t offset     = (cluster * 4) % BLOCK_SIZE;

    uint8_t buf[BLOCK_SIZE];
    if (fat32_read(dev, (Fat32Volume*)vol, fat_sector, buf, 1) < 0) return -1;

    uint32_t old = rd32(buf + offset);
    // Preserve top 4 reserved bits
    buf[offset]     = value & 0xFF;
    buf[offset + 1] = (value >> 8) & 0xFF;
    buf[offset + 2] = (value >> 16) & 0xFF;
    buf[offset + 3] = (old & 0xF0) | ((value >> 24) & 0x0F);

    if (fat32_write(dev, (Fat32Volume*)vol, fat_sector, buf, 1) < 0) return -1;
    return 0;
}

// Find a free cluster in the FAT. Returns cluster number or 0 on failure.
static uint32_t fat_alloc_cluster(IBlockDevice* dev, const Fat32Volume* vol) {
    for (uint32_t c = 2; c < vol->total_clusters + 2; c++) {
        uint32_t fat_sector = vol->fat_start_sector + (c * 4) / BLOCK_SIZE;
        uint32_t offset     = (c * 4) % BLOCK_SIZE;

        uint8_t buf[BLOCK_SIZE];
        if (fat32_read(dev, (Fat32Volume*)vol, fat_sector, buf, 1) < 0) continue;

        if (rd32(buf + offset) == CLUSTER_FREE) {
            // Mark as end-of-chain
            buf[offset]     = 0xF8;
            buf[offset + 1] = 0xFF;
            buf[offset + 2] = 0xFF;
            buf[offset + 3] = 0x0F;
            if (fat32_write(dev, (Fat32Volume*)vol, fat_sector, buf, 1) < 0) return 0;
            return c;
        }
    }
    return 0; // No free clusters
}

// Follow cluster chain to get the Nth cluster. Returns 0 on failure.
static uint32_t fat_follow_chain(IBlockDevice* dev, const Fat32Volume* vol,
                                  uint32_t start, uint32_t n) {
    uint32_t cluster = start;
    for (uint32_t i = 0; i < n; i++) {
        if (cluster < 2 || cluster >= vol->total_clusters + 2) return 0;
        uint32_t next;
        if (fat_read_entry(dev, vol, cluster, &next) < 0) return 0;
        if (next >= CLUSTER_EOC) return 0;
        cluster = next;
    }
    return cluster;
}

// Extend cluster chain by one cluster. Returns new end cluster or 0.
static uint32_t fat_extend_chain(IBlockDevice* dev, const Fat32Volume* vol,
                                  uint32_t current_end) {
    uint32_t new_cluster = fat_alloc_cluster(dev, vol);
    if (new_cluster == 0) return 0;
    // Link current end to new cluster
    if (fat_write_entry(dev, vol, current_end, new_cluster) < 0) return 0;
    return new_cluster;
}

// ============================================================================
// Directory Operations
// ============================================================================

// Parsed directory entry result
typedef struct {
    uint32_t first_cluster;
    uint32_t file_size;
    uint8_t  attr;
    char     short_name[12]; // "NAME.EXT\0"
    // On-disk position (set by walk_directory)
    uint32_t entry_sector;   // Sector containing this entry
    uint32_t entry_offset;   // Byte offset within sector
} DirEntry;

// Build 8.3 short name from raw directory entry
static void build_short_name(const Fat32DirEntry* raw, char out[12]) {
    int pos = 0;
    for (int i = 0; i < 8 && raw->name[i] != ' '; i++) {
        out[pos++] = raw->name[i];
    }
    if (raw->ext[0] != ' ') {
        out[pos++] = '.';
        for (int i = 0; i < 3 && raw->ext[i] != ' '; i++) {
            out[pos++] = raw->ext[i];
        }
    }
    out[pos] = '\0';
}

// Callback-based directory walker.
// Calls `cb(entry, ctx)` for each valid (non-deleted, non-LFN, non-volume-label) entry.
// Returns 0 if callback returned 0 (match found), -1 if end of directory or error.
typedef int (*dir_walk_fn)(const DirEntry* entry, void* ctx);

static int walk_directory(IBlockDevice* dev, const Fat32Volume* vol,
                          uint32_t start_cluster, dir_walk_fn cb, void* ctx) {
    uint32_t cluster = start_cluster;
    uint32_t visited = 0;

    while (cluster >= 2 && cluster < CLUSTER_EOC
           && cluster < vol->total_clusters + 2
           && visited++ < vol->total_clusters) {
        uint32_t sector = cluster_to_sector(vol, cluster);

        for (uint32_t s = 0; s < vol->sectors_per_cluster; s++) {
            uint8_t buf[BLOCK_SIZE];
            if (fat32_read(dev, (Fat32Volume*)vol, sector + s, buf, 1) < 0) return -1;

            for (uint32_t e = 0; e < BLOCK_SIZE / 32; e++) {
                const Fat32DirEntry* raw = (const Fat32DirEntry*)(buf + e * 32);

                // End of directory
                if (raw->name[0] == DIR_ENTRY_LAST) return -1;
                // Free entry — skip
                if (raw->name[0] == DIR_ENTRY_FREE) continue;
                // LFN entry — skip
                if (raw->attr == FAT32_ATTR_LFN) continue;
                // Volume label — skip
                if (raw->attr & FAT32_ATTR_VOL_LABEL) continue;

                // Valid entry
                DirEntry entry;
                entry.first_cluster = ((uint32_t)rd16(&raw->first_cluster_high) << 16) |
                                       rd16(&raw->first_cluster_low);
                entry.file_size = rd32(&raw->file_size);
                entry.attr = raw->attr;
                entry.entry_sector = sector + s;
                entry.entry_offset = e * 32;
                build_short_name(raw, entry.short_name);

                if (cb(&entry, ctx) == 0) return 0;
            }
        }

        // Follow FAT chain
        uint32_t next;
        if (fat_read_entry(dev, vol, cluster, &next) < 0) return -1;
        cluster = next;
    }
    return -1;
}

// ---- Find-file-by-name callback ----
typedef struct {
    const char* target;
    DirEntry    result;
} FindByNameCtx;

// Case-insensitive comparison for FAT32 8.3 names
static int fat32_name_match(const char* a, const char* b) {
    while (*a && *b) {
        char ca = *a, cb = *b;
        if (ca >= 'a' && ca <= 'z') ca -= 32;
        if (cb >= 'a' && cb <= 'z') cb -= 32;
        if (ca != cb) return 0;
        a++; b++;
    }
    return *a == *b;
}

static int find_by_name_cb(const DirEntry* entry, void* ctx) {
    FindByNameCtx* fctx = (FindByNameCtx*)ctx;
    if (fat32_name_match(fctx->target, entry->short_name)) {
        fctx->result = *entry;
        return 0; // Found
    }
    return -1; // Continue
}

// ---- Directory listing callback ----
typedef struct {
    char*  buffer;
    size_t buf_size;
    size_t written;
} ListDirCtx;

static int list_dir_cb(const DirEntry* entry, void* ctx) {
    ListDirCtx* lctx = (ListDirCtx*)ctx;

    size_t name_len = strlen(entry->short_name);
    // Need name_len + 1 (newline) + 1 (null terminator at end)
    if (lctx->written + name_len + 2 > lctx->buf_size) return -1;

    for (size_t i = 0; i < name_len; i++) {
        lctx->buffer[lctx->written++] = entry->short_name[i];
    }
    lctx->buffer[lctx->written++] = '\n';

    return -1; // Continue walking
}

// ============================================================================
// Path Resolution (subdirectory support)
// ============================================================================

// Resolve a path like "subdir/file.txt" starting from root_cluster.
// Splits on '/', walks into subdirectories.
static int resolve_path(IBlockDevice* dev, const Fat32Volume* vol,
                        const char* path, DirEntry* result) {
    uint32_t dir_cluster = vol->root_cluster;

    while (*path == '/') path++; // Skip leading slashes

    while (*path) {
        // Find end of this path component
        size_t comp_len = 0;
        const char* start = path;
        while (*path && *path != '/') {
            comp_len++;
            path++;
        }

        // Copy component to a buffer (null-terminated)
        char component[13];
        if (comp_len > 12) return -1;
        for (size_t i = 0; i < comp_len; i++) component[i] = start[i];
        component[comp_len] = '\0';

        // Skip trailing slash
        while (*path == '/') path++;

        // Walk current directory looking for this component
        FindByNameCtx fctx = { .target = component };
        if (walk_directory(dev, vol, dir_cluster, find_by_name_cb, &fctx) < 0) {
            return -1; // Not found
        }

        if (*path == '\0') {
            // Last component — this is the file/dir we want
            *result = fctx.result;
            return 0;
        }

        // Intermediate component — must be a directory
        if (!(fctx.result.attr & FAT32_ATTR_DIR)) return -1;
        if (fctx.result.first_cluster < 2) return -1;
        dir_cluster = fctx.result.first_cluster;
    }

    return -1;
}

// Resolve parent directory for a path, returning its cluster.
// Sets *filename to point at the last path component.
static uint32_t resolve_parent(IBlockDevice* dev, const Fat32Volume* vol,
                                const char* path, const char** filename) {
    const char* last_slash = NULL;
    for (const char* p = path; *p; p++) {
        if (*p == '/') last_slash = p;
    }

    *filename = last_slash ? last_slash + 1 : path;

    if (!last_slash) {
        return vol->root_cluster;
    }

    size_t parent_len = (size_t)(last_slash - path);
    // Strip trailing slashes from parent
    while (parent_len > 0 && path[parent_len - 1] == '/') parent_len--;
    if (parent_len == 0) return vol->root_cluster;

    char parent_path[256];
    if (parent_len >= sizeof(parent_path)) return 0;
    for (size_t i = 0; i < parent_len; i++) parent_path[i] = path[i];
    parent_path[parent_len] = '\0';

    DirEntry parent_entry;
    if (resolve_path(dev, vol, parent_path, &parent_entry) < 0) return 0;
    if (!(parent_entry.attr & FAT32_ATTR_DIR)) return 0;

    return parent_entry.first_cluster < 2 ? vol->root_cluster : parent_entry.first_cluster;
}

// Convert a filename to FAT32 8.3 format (uppercase, space-padded).
static void make_83_name(const char* input, uint8_t name83[8], uint8_t ext83[3]) {
    for (int i = 0; i < 8; i++) name83[i] = ' ';
    for (int i = 0; i < 3; i++) ext83[i] = ' ';

    int ni = 0;
    const char* p = input;
    while (*p && *p != '.' && ni < 8) {
        char c = *p++;
        if (c >= 'a' && c <= 'z') c -= 32;
        name83[ni++] = (uint8_t)c;
    }

    if (*p == '.') {
        p++;
        int ei = 0;
        while (*p && ei < 3) {
            char c = *p++;
            if (c >= 'a' && c <= 'z') c -= 32;
            ext83[ei++] = (uint8_t)c;
        }
    }
}

// Free all clusters in a chain starting from start_cluster.
static void fat_free_chain(IBlockDevice* dev, const Fat32Volume* vol,
                            uint32_t start_cluster) {
    uint32_t cluster = start_cluster;
    uint32_t visited = 0;
    while (cluster >= 2 && cluster < CLUSTER_EOC
           && cluster < vol->total_clusters + 2
           && visited++ < vol->total_clusters) {
        uint32_t next;
        if (fat_read_entry(dev, vol, cluster, &next) < 0) break;
        fat_write_entry(dev, vol, cluster, CLUSTER_FREE);
        cluster = next;
    }
}

// Ensure the file has enough clusters to cover needed_size bytes.
static int fat32_ensure_clusters(Fat32File* f, uint64_t needed_size) {
    if (needed_size <= f->file_size && f->start_cluster >= 2) return 0;

    uint32_t clusters_needed = (uint32_t)((needed_size + f->volume->cluster_size - 1) /
                                           f->volume->cluster_size);
    if (clusters_needed == 0) return 0;

    if (f->start_cluster < 2) {
        uint32_t c = fat_alloc_cluster(f->dev, f->volume);
        if (c == 0) return -1;
        f->start_cluster = c;
        f->current_cluster = c;
        if (clusters_needed <= 1) goto done;
    }

    // Walk to end of existing chain
    uint32_t last = f->start_cluster;
    uint32_t count = 1;
    while (1) {
        uint32_t next;
        if (fat_read_entry(f->dev, f->volume, last, &next) < 0) return -1;
        if (next >= CLUSTER_EOC) break;
        last = next;
        count++;
    }

    // Extend chain until we have enough clusters
    while (count < clusters_needed) {
        uint32_t new_c = fat_extend_chain(f->dev, f->volume, last);
        if (new_c == 0) return -1;
        last = new_c;
        count++;
    }

done:
    f->file_size = needed_size;
    return 0;
}

// Update the on-disk directory entry with current file_size.
static int fat32_update_dir_entry_size(Fat32File* f) {
    if (f->dir_entry_sector == 0) return -1;

    uint8_t buf[BLOCK_SIZE];
    if (fat32_read(f->dev, f->volume, f->dir_entry_sector, buf, 1) < 0) return -1;

    Fat32DirEntry* entry = (Fat32DirEntry*)(buf + f->dir_entry_offset);
    uint32_t sz = (uint32_t)f->file_size;
    entry->file_size = sz;
    // Byte 28-31: little-endian file size
    buf[f->dir_entry_offset + 28] = sz & 0xFF;
    buf[f->dir_entry_offset + 29] = (sz >> 8) & 0xFF;
    buf[f->dir_entry_offset + 30] = (sz >> 16) & 0xFF;
    buf[f->dir_entry_offset + 31] = (sz >> 24) & 0xFF;

    return fat32_write(f->dev, f->volume, f->dir_entry_sector, buf, 1) < 0 ? -1 : 0;
}

// ============================================================================
// FAT32 File Operations
// ============================================================================

static void fat32_file_destroy(NevaObject* self) {
    kfree(self);
}

static int fat32_file_read_internal(Fat32File* f, char* buffer, uint32_t size) {
    if (f->position >= f->file_size) return 0;

    uint32_t remaining = (uint32_t)(f->file_size - f->position);
    uint32_t to_read = (size < remaining) ? size : remaining;

    uint8_t* dst = (uint8_t*)buffer;
    uint32_t bytes_left = to_read;

    // Figure out which cluster in the chain we need
    uint32_t cluster_idx = (uint32_t)(f->position / f->volume->cluster_size);
    uint32_t offset_in_cluster = (uint32_t)(f->position % f->volume->cluster_size);

    uint32_t cluster = fat_follow_chain(f->dev, f->volume, f->start_cluster, cluster_idx);
    if (cluster == 0) return 0;

    while (bytes_left > 0 && cluster >= 2 && cluster < CLUSTER_EOC) {
        uint32_t sector_in_cluster = offset_in_cluster / BLOCK_SIZE;
        uint32_t offset_in_sector  = offset_in_cluster % BLOCK_SIZE;

        for (uint32_t s = sector_in_cluster;
             s < f->volume->sectors_per_cluster && bytes_left > 0; s++) {
            uint32_t sector_num = cluster_to_sector(f->volume, cluster) + s;

            uint8_t buf[BLOCK_SIZE];
            if (fat32_read(f->dev, f->volume, sector_num, buf, 1) < 0) break;

            uint32_t available = BLOCK_SIZE - offset_in_sector;
            uint32_t copy_size = (bytes_left < available) ? bytes_left : available;

            memcpy(dst, buf + offset_in_sector, copy_size);

            dst += copy_size;
            bytes_left -= copy_size;
            offset_in_sector = 0; // Only first sector has offset
        }

        offset_in_cluster = 0;

        if (bytes_left > 0) {
            uint32_t next;
            if (fat_read_entry(f->dev, f->volume, cluster, &next) < 0) break;
            cluster = next;
        }
    }

    f->position += to_read - bytes_left;
    return (int)(to_read - bytes_left);
}

static int fat32_file_write_internal(Fat32File* f, const char* buffer, uint32_t size) {
    if (size == 0) return 0;

    // Extend file if writing past EOF
    if (f->position + size > f->file_size) {
        if (fat32_ensure_clusters(f, f->position + size) < 0) return -1;
        if (fat32_update_dir_entry_size(f) < 0) return -1;
    }

    if (f->start_cluster < 2) return -1;

    const uint8_t* src = (const uint8_t*)buffer;
    uint32_t bytes_left = size;

    uint32_t cluster_idx = (uint32_t)(f->position / f->volume->cluster_size);
    uint32_t offset_in_cluster = (uint32_t)(f->position % f->volume->cluster_size);

    uint32_t cluster = fat_follow_chain(f->dev, f->volume, f->start_cluster, cluster_idx);
    if (cluster == 0) return -1;

    while (bytes_left > 0 && cluster >= 2 && cluster < CLUSTER_EOC) {
        uint32_t sector_in_cluster = offset_in_cluster / BLOCK_SIZE;
        uint32_t offset_in_sector  = offset_in_cluster % BLOCK_SIZE;

        for (uint32_t s = sector_in_cluster;
             s < f->volume->sectors_per_cluster && bytes_left > 0; s++) {
            uint32_t sector_num = cluster_to_sector(f->volume, cluster) + s;

            uint8_t buf[BLOCK_SIZE];
            // Read-modify-write if partial sector
            if (offset_in_sector != 0 || bytes_left < BLOCK_SIZE) {
                if (fat32_read(f->dev, f->volume, sector_num, buf, 1) < 0) return -1;
            } else {
                for (int i = 0; i < BLOCK_SIZE; i++) buf[i] = 0;
            }

            uint32_t available = BLOCK_SIZE - offset_in_sector;
            uint32_t copy_size = (bytes_left < available) ? bytes_left : available;

            memcpy(buf + offset_in_sector, src, copy_size);

            if (fat32_write(f->dev, f->volume, sector_num, buf, 1) < 0) return -1;

            src += copy_size;
            bytes_left -= copy_size;
            offset_in_sector = 0;
        }

        offset_in_cluster = 0;

        if (bytes_left > 0) {
            uint32_t next;
            if (fat_read_entry(f->dev, f->volume, cluster, &next) < 0) break;
            cluster = next;
        }
    }

    f->position += size - bytes_left;
    return (int)(size - bytes_left);
}

static uint64_t fat32_file_rpc(NevaObject* self, const NevaMessage* msg) {
    Fat32File* f = (Fat32File*)self;

    switch (msg->method) {
    case FILE_RPC_READ: {
        uint32_t max_size = (uint32_t)msg->arg1;
        if (max_size == 0) max_size = 64;
        if (msg->caller) {
            if (max_size > FILE_RPC_IO_MAX) max_size = FILE_RPC_IO_MAX;
            if (!rpc_range_accessible(msg, (uintptr_t)msg->arg0, max_size, 1)) {
                return (uint64_t)-1;
            }
            char* data = (char*)kmalloc(FILE_RPC_IO_MAX);
            if (!data) return (uint64_t)-1;
            int read = fat32_file_read_internal(f, data, max_size);
            if (read < 0
                || copy_to_rpc(msg, (uintptr_t)msg->arg0, data, (size_t)read) < 0) {
                kfree(data);
                return (uint64_t)-1;
            }
            kfree(data);
            return (uint64_t)read;
        }
        return (uint64_t)fat32_file_read_internal(f, (char*)msg->arg0, max_size);
    }
    case FILE_RPC_WRITE: {
        if (msg->caller && msg->arg1 > FILE_RPC_IO_MAX) return (uint64_t)-1;
        uint32_t size = (uint32_t)msg->arg1;
        if (msg->caller) {
            char* data = (char*)kmalloc(FILE_RPC_IO_MAX);
            if (!data) return (uint64_t)-1;
            if (copy_from_rpc(msg, data, (uintptr_t)msg->arg0, size) < 0) {
                kfree(data);
                return (uint64_t)-1;
            }
            uint64_t irq = spinlock_acquire_irqsave(&f->volume->mutation_lock);
            uint64_t old_position = f->position;
            uint64_t old_size = f->file_size;
            uint64_t result = (uint64_t)-1;
            if (!f->volume->failed && fs_journal_begin(&f->volume->journal) == 0) {
                int written = fat32_file_write_internal(f, data, size);
                if (written >= 0 && !f->volume->failed
                    && fs_journal_commit(&f->volume->journal) == 0) {
                    result = (uint64_t)written;
                } else {
                    fs_journal_abort(&f->volume->journal);
                    f->position = old_position;
                    f->file_size = old_size;
                    if (written >= 0) f->volume->failed = 1;
                }
            }
            spinlock_release(&f->volume->mutation_lock);
            spinlock_irq_restore(irq);
            kfree(data);
            return result;
        }
        uint64_t irq = spinlock_acquire_irqsave(&f->volume->mutation_lock);
        uint64_t old_position = f->position;
        uint64_t old_size = f->file_size;
        uint64_t result = (uint64_t)-1;
        if (!f->volume->failed && fs_journal_begin(&f->volume->journal) == 0) {
            int written = fat32_file_write_internal(
                f, (const char*)msg->arg0, (uint32_t)msg->arg1);
            if (written >= 0 && !f->volume->failed
                && fs_journal_commit(&f->volume->journal) == 0) {
                result = (uint64_t)written;
            } else {
                fs_journal_abort(&f->volume->journal);
                f->position = old_position;
                f->file_size = old_size;
                if (written >= 0) f->volume->failed = 1;
            }
        }
        spinlock_release(&f->volume->mutation_lock);
        spinlock_irq_restore(irq);
        return result;
    }
    case FILE_RPC_CLOSE:
        return 0;
    case FILE_RPC_SIZE:
        return f->file_size;
    case FILE_RPC_SEEK: {
        uint64_t pos = msg->arg0;
        if (pos > f->file_size) pos = f->file_size;
        f->position = pos;
        return f->position;
    }
    }
    return (uint64_t)-1;
}

static const IFileVTable fat32_file_vtable = {
    .base_vtable = { .rpc = fat32_file_rpc, .get_type = NULL, .destroy = fat32_file_destroy },
    .read  = NULL,
    .write = NULL,
};

// ============================================================================
// FAT32 Volume Operations (IVfs)
// ============================================================================

static uint64_t fat32_volume_rpc_unlocked(NevaObject* self, const NevaMessage* msg) {
    Fat32Volume* vol = (Fat32Volume*)self;

    if (msg->method == VFS_RPC_OPEN) {
        const char* path = (const char*)msg->arg0;

        DirEntry entry;
        if (resolve_path(vol->dev, vol, path, &entry) < 0) return 0;

        // Allocate file object
        Fat32File* f = (Fat32File*)kmalloc(sizeof(Fat32File));
        if (!f) return 0;
        for (size_t i = 0; i < sizeof(Fat32File); i++) ((uint8_t*)f)[i] = 0;

        object_init_typed(&f->interface.base,
                          (const INevaObjectVTable*)&fat32_file_vtable,
                          NEVA_OBJECT_FILE);
        f->dev = vol->dev;
        f->volume = vol;
        f->start_cluster = entry.first_cluster;
        f->current_cluster = entry.first_cluster;
        f->file_size = entry.file_size;
        f->position = 0;
        f->dir_entry_sector = entry.entry_sector;
        f->dir_entry_offset = entry.entry_offset;

        return handle_register_owned(&f->interface.base);
    }

    if (msg->method == VFS_RPC_LIST) {
        char* buf = (char*)msg->arg0;
        size_t buf_size = (size_t)msg->arg1;
        if (!buf || buf_size == 0) return 0;

        ListDirCtx ctx = { .buffer = buf, .buf_size = buf_size, .written = 0 };
        walk_directory(vol->dev, vol, vol->root_cluster, list_dir_cb, &ctx);

        // Null-terminate
        if (ctx.written < ctx.buf_size) {
            ctx.buffer[ctx.written] = '\0';
        } else {
            ctx.buffer[ctx.buf_size - 1] = '\0';
        }
        return ctx.written;
    }

    if (msg->method == VFS_RPC_CREATE) {
        const char* path = (const char*)msg->arg0;
        const char* filename;
        uint32_t parent_cluster = resolve_parent(vol->dev, vol, path, &filename);
        if (parent_cluster == 0) return (uint64_t)-1;

        // Check file doesn't already exist
        FindByNameCtx check = { .target = filename };
        if (walk_directory(vol->dev, vol, parent_cluster, find_by_name_cb, &check) == 0) {
            return (uint64_t)-1; // Already exists
        }

        // Build 8.3 name
        uint8_t name83[8], ext83[3];
        make_83_name(filename, name83, ext83);

        // Allocate one cluster for the new file
        uint32_t new_cluster = fat_alloc_cluster(vol->dev, vol);
        if (new_cluster == 0) return (uint64_t)-1;

        // Zero the new cluster
        uint8_t zero_buf[BLOCK_SIZE];
        for (int i = 0; i < BLOCK_SIZE; i++) zero_buf[i] = 0;
        for (uint32_t s = 0; s < vol->sectors_per_cluster; s++) {
            if (fat32_write(vol->dev, vol,
                            cluster_to_sector(vol, new_cluster) + s,
                            zero_buf, 1) < 0) {
                return (uint64_t)-1;
            }
        }

        // Find a free directory entry slot in parent
        uint32_t cluster = parent_cluster;
        while (cluster >= 2 && cluster < CLUSTER_EOC) {
            uint32_t sector = cluster_to_sector(vol, cluster);
            for (uint32_t s = 0; s < vol->sectors_per_cluster; s++) {
                uint8_t buf[BLOCK_SIZE];
                if (fat32_read(vol->dev, vol, sector + s, buf, 1) < 0) break;

                for (uint32_t e = 0; e < BLOCK_SIZE / 32; e++) {
                    uint8_t first = buf[e * 32];
                    if (first == DIR_ENTRY_LAST || first == DIR_ENTRY_FREE) {
                        // Build directory entry
                        Fat32DirEntry* de = (Fat32DirEntry*)(buf + e * 32);
                        for (int i = 0; i < 8; i++) de->name[i] = name83[i];
                        for (int i = 0; i < 3; i++) de->ext[i] = ext83[i];
                        de->attr = 0x20; // Archive
                        de->nt_reserved = 0;
                        de->create_time_tenth = 0;
                        de->create_time = 0;
                        de->create_date = 0;
                        de->access_date = 0;
                        de->first_cluster_high = (uint16_t)(new_cluster >> 16);
                        de->modify_time = 0;
                        de->modify_date = 0;
                        de->first_cluster_low = (uint16_t)(new_cluster & 0xFFFF);
                        de->file_size = 0;

                        // If we're replacing the LAST marker, and there are more
                        // entries after this, add a new LAST marker
                        if (first == DIR_ENTRY_LAST && e + 1 < BLOCK_SIZE / 32) {
                            buf[(e + 1) * 32] = DIR_ENTRY_LAST;
                        }

                        if (fat32_write(vol->dev, vol, sector + s, buf, 1) < 0) {
                            return (uint64_t)-1;
                        }

                        // Now open the new file and return its handle
                        Fat32File* f = (Fat32File*)kmalloc(sizeof(Fat32File));
                        if (!f) return (uint64_t)-1;
                        for (size_t i = 0; i < sizeof(Fat32File); i++)
                            ((uint8_t*)f)[i] = 0;

                        object_init_typed(
                            &f->interface.base,
                            (const INevaObjectVTable*)&fat32_file_vtable,
                            NEVA_OBJECT_FILE);
                        f->dev = vol->dev;
                        f->volume = vol;
                        f->start_cluster = new_cluster;
                        f->current_cluster = new_cluster;
                        f->file_size = 0;
                        f->position = 0;
                        f->dir_entry_sector = sector + s;
                        f->dir_entry_offset = e * 32;

                        return handle_register_owned(&f->interface.base);
                    }
                }
            }

            uint32_t next;
            if (fat_read_entry(vol->dev, vol, cluster, &next) < 0) break;
            cluster = next;
        }

        // No free slot found — could extend directory cluster chain
        // For now, return failure
        return (uint64_t)-1;
    }

    if (msg->method == VFS_RPC_UNLINK) {
        const char* path = (const char*)msg->arg0;

        DirEntry entry;
        if (resolve_path(vol->dev, vol, path, &entry) < 0) return (uint64_t)-1;

        // Don't delete directories
        if (entry.attr & FAT32_ATTR_DIR) return (uint64_t)-1;

        // Free the file's cluster chain
        fat_free_chain(vol->dev, vol, entry.first_cluster);

        // Mark directory entry as deleted
        uint8_t buf[BLOCK_SIZE];
        if (fat32_read(vol->dev, vol, entry.entry_sector, buf, 1) < 0) {
            return (uint64_t)-1;
        }
        buf[entry.entry_offset] = DIR_ENTRY_FREE;
        if (fat32_write(vol->dev, vol, entry.entry_sector, buf, 1) < 0) {
            return (uint64_t)-1;
        }

        return 0;
    }

    if (msg->method == VFS_RPC_RENAME) {
        const char* old_path = (const char*)msg->arg0;
        const char* new_path = (const char*)msg->arg1;
        const char* old_name;
        const char* new_name;
        uint32_t old_parent = resolve_parent(vol->dev, vol, old_path, &old_name);
        uint32_t new_parent = resolve_parent(vol->dev, vol, new_path, &new_name);
        if (old_parent == 0 || old_parent != new_parent) return (uint64_t)-1;

        FindByNameCtx old_ctx = { .target = old_name };
        if (walk_directory(vol->dev, vol, old_parent,
                           find_by_name_cb, &old_ctx) < 0) {
            return (uint64_t)-1;
        }
        FindByNameCtx new_ctx = { .target = new_name };
        if (walk_directory(vol->dev, vol, new_parent,
                           find_by_name_cb, &new_ctx) == 0) {
            return (uint64_t)-1;
        }

        uint8_t buf[BLOCK_SIZE];
        if (fat32_read(vol->dev, vol, old_ctx.result.entry_sector, buf, 1) < 0) {
            return (uint64_t)-1;
        }
        uint8_t name83[8];
        uint8_t ext83[3];
        make_83_name(new_name, name83, ext83);
        Fat32DirEntry* entry = (Fat32DirEntry*)(buf + old_ctx.result.entry_offset);
        memcpy(entry->name, name83, sizeof(name83));
        memcpy(entry->ext, ext83, sizeof(ext83));
        return fat32_write(vol->dev, vol, old_ctx.result.entry_sector, buf, 1) < 0
            ? (uint64_t)-1 : 0;
    }

    return (uint64_t)-1;
}

static uint64_t fat32_volume_rpc_trusted(NevaObject* self, const NevaMessage* msg) {
    Fat32Volume* vol = (Fat32Volume*)self;
    int mutating = msg->method == VFS_RPC_CREATE
        || msg->method == VFS_RPC_UNLINK
        || msg->method == VFS_RPC_RENAME;
    if (!mutating) return fat32_volume_rpc_unlocked(self, msg);

    uint64_t irq = spinlock_acquire_irqsave(&vol->mutation_lock);
    uint64_t result = (uint64_t)-1;
    if (!vol->failed && fs_journal_begin(&vol->journal) == 0) {
        result = fat32_volume_rpc_unlocked(self, msg);
        if (result == (uint64_t)-1
            || (msg->method == VFS_RPC_CREATE && result == 0)) {
            fs_journal_abort(&vol->journal);
            result = (uint64_t)-1;
        } else if (vol->failed || fs_journal_commit(&vol->journal) < 0) {
            if (vol->journal.active) fs_journal_abort(&vol->journal);
            if (msg->method == VFS_RPC_CREATE && result != 0) {
                handle_release((neva_handle_t)result);
            }
            vol->failed = 1;
            result = (uint64_t)-1;
        }
    }
    spinlock_release(&vol->mutation_lock);
    spinlock_irq_restore(irq);
    return result;
}

static uint64_t fat32_volume_rpc(NevaObject* self, const NevaMessage* msg) {
    return vfs_dispatch_with_user_copy(self, msg, fat32_volume_rpc_trusted);
}

static const IVfsVTable fat32_volume_vtable = {
    .base_vtable = { .rpc = fat32_volume_rpc, .get_type = NULL, .destroy = NULL },
    .open = NULL,
};

// ============================================================================
// Mount
// ============================================================================

IVfs* fat32_mount(IBlockDevice* block_dev) {
    if (!block_dev) return NULL;

    const IBlockDeviceVTable* block_vtable = blk_vt(block_dev);
    uint64_t device_sectors = block_vtable->get_size(block_dev);
    if (device_sectors < FAT32_JOURNAL_START + FAT32_JOURNAL_SECTORS
        || !block_vtable->flush) {
        return NULL;
    }

    // Read boot sector into a full 512-byte buffer (Fat32BootSector is only 90 bytes)
    uint8_t bs_buf[BLOCK_SIZE];
    if (block_vtable->read(block_dev, 0, bs_buf, 1) != 1) return NULL;
    const Fat32BootSector* bs = (const Fat32BootSector*)bs_buf;

    uint32_t reserved = rd16(&bs->reserved_sectors);
    uint32_t fat_size = rd32(&bs->fat_size_32);
    uint32_t total_sectors = rd32(&bs->total_sectors_32);
    uint32_t sectors_per_cluster = bs->sectors_per_cluster;
    uint64_t fat_sectors = (uint64_t)bs->num_fats * fat_size;
    uint64_t data_start = (uint64_t)reserved + fat_sectors;

    // This driver supports 512-byte FAT32 volumes with a Neva recovery journal
    // in reserved sectors 8-31. Reject every geometry that could escape the
    // advertised device or make cluster arithmetic wrap.
    if (memcmp(bs->fs_type, "FAT32", 5) != 0
        || rd16(bs_buf + 510) != 0xAA55
        || rd16(&bs->bytes_per_sector) != BLOCK_SIZE
        || sectors_per_cluster == 0
        || sectors_per_cluster > BLOCK_RPC_MAX_SECTORS
        || (sectors_per_cluster & (sectors_per_cluster - 1)) != 0
        || reserved < FAT32_JOURNAL_START + FAT32_JOURNAL_SECTORS
        || bs->num_fats == 0 || bs->num_fats > 2
        || fat_size == 0 || total_sectors == 0
        || total_sectors > device_sectors
        || data_start >= total_sectors
        || rd16(&bs->root_entries) != 0
        || rd16(&bs->fat_size_16) != 0
        || rd16(&bs->fs_version) != 0) {
        return NULL;
    }

    uint64_t total_clusters = (total_sectors - data_start) / sectors_per_cluster;
    uint64_t fat_entries = ((uint64_t)fat_size * BLOCK_SIZE) / sizeof(uint32_t);
    uint32_t root_cluster = rd32(&bs->root_cluster);
    if (total_clusters == 0 || total_clusters > UINT32_MAX - 2
        || fat_entries < total_clusters + 2
        || root_cluster < 2 || root_cluster >= total_clusters + 2) {
        return NULL;
    }

    // Allocate volume
    Fat32Volume* vol = (Fat32Volume*)kmalloc(sizeof(Fat32Volume));
    if (!vol) return NULL;
    for (size_t i = 0; i < sizeof(Fat32Volume); i++) ((uint8_t*)vol)[i] = 0;

    object_init_typed(&vol->interface.base,
                      (const INevaObjectVTable*)&fat32_volume_vtable,
                      NEVA_OBJECT_VFS);
    vol->dev = block_dev;
    vol->sectors_per_cluster = sectors_per_cluster;
    vol->cluster_size = sectors_per_cluster * BLOCK_SIZE;
    vol->fat_start_sector = reserved;
    vol->data_start_sector = (uint32_t)data_start;
    vol->root_cluster = root_cluster;
    vol->total_clusters = (uint32_t)total_clusters;
    spinlock_init(&vol->mutation_lock);
    if (fs_journal_init(&vol->journal, block_dev, FAT32_JOURNAL_START,
                        FAT32_JOURNAL_SECTORS) < 0
        || fs_journal_recover(&vol->journal) < 0) {
        kfree(vol);
        return NULL;
    }

    LOG_INFO_U("FAT32: clusters=", vol->total_clusters);
    LOG_INFO_U("FAT32: root_cluster=", vol->root_cluster);

    return &vol->interface;
}
