//
// nevfs — Neva Filesystem Implementation
// Simple read-write filesystem with Unix permissions, hardlinks, symlinks.
//

#include "nevfs.h"
#include "block.h"
#include "handle.h"
#include "debug.h"
#include "thread.h"
#include "user_access.h"
#include "vfs_user_access.h"
#include "fs_journal.h"
#include <stddef.h>
#include <stdint.h>

// External functions
extern int strcmp(const char* s1, const char* s2);
extern void* memcpy(void* dest, const void* src, size_t n);
extern void* memset(void* s, int c, size_t n);
extern size_t strlen(const char* s);
extern int strncmp(const char* s1, const char* s2, size_t n);
extern void* kmalloc(size_t size);
extern void kfree(void* ptr);
extern uint64_t spinlock_acquire_irqsave(SpinLock* l);
extern void spinlock_irq_restore(uint64_t daif_state);

// Block device vtable accessor
static inline const IBlockDeviceVTable* blk_vt(IBlockDevice* dev) {
    return (const IBlockDeviceVTable*)dev->base.vtable;
}

#define NEVFS_JOURNAL_BLOCKS 16U

// ============================================================================
// Helper: current time as monotonic ms (good enough for timestamps)
// ============================================================================
static uint64_t nevfs_now(void) {
    extern uint64_t scheduler_uptime_ticks_get(void);
    return scheduler_uptime_ticks_get();
}

// ============================================================================
// Block I/O helpers
// ============================================================================

static int nevfs_read_block(NevfsVolume* vol, uint32_t block, void* buf) {
    if (vol->blocks_count != 0 && block >= vol->blocks_count) return -1;
    uint64_t sector = (uint64_t)block * vol->sectors_per_block;
    if (sector > UINT32_MAX) return -1;
    if (vol->journal && vol->journal->active) {
        return fs_journal_read(vol->journal, sector, buf,
                               vol->sectors_per_block) < 0 ? -1 : 0;
    }
    return blk_vt(vol->dev)->read(vol->dev, (uint32_t)sector, buf,
                                  vol->sectors_per_block) < 0 ? -1 : 0;
}

static int nevfs_write_block(NevfsVolume* vol, uint32_t block, const void* buf) {
    if (block >= vol->blocks_count) return -1;
    uint64_t sector = (uint64_t)block * vol->sectors_per_block;
    if (!vol->journal || !vol->journal->active || sector > UINT32_MAX) return -1;
    if (fs_journal_write(vol->journal, sector, buf,
                         vol->sectors_per_block) < 0) {
        vol->failed = 1;
        return -1;
    }
    return 0;
}

// ============================================================================
// Superblock write
// ============================================================================

static int nevfs_write_sb(NevfsVolume* vol) {
    uint8_t buf[NEVFS_BLOCK_SIZE];
    memset(buf, 0, NEVFS_BLOCK_SIZE);
    memcpy(buf, &vol->sb, sizeof(NevfsSuperblock));
    return nevfs_write_block(vol, 1, buf);
}

static int nevfs_write_group_desc(NevfsVolume* vol, uint32_t group) {
    if (group >= vol->num_groups) return -1;
    uint32_t byte_offset = group * sizeof(NevfsGroupDesc);
    uint32_t block = 2 + byte_offset / NEVFS_BLOCK_SIZE;
    uint32_t offset = byte_offset % NEVFS_BLOCK_SIZE;
    uint8_t* buffer = (uint8_t*)kmalloc(NEVFS_BLOCK_SIZE);
    if (!buffer) return -1;
    if (nevfs_read_block(vol, block, buffer) < 0) {
        kfree(buffer);
        return -1;
    }
    memcpy(buffer + offset, &vol->gdt[group], sizeof(NevfsGroupDesc));
    int result = nevfs_write_block(vol, block, buffer);
    kfree(buffer);
    return result;
}

// ============================================================================
// Inode I/O
// ============================================================================

static int nevfs_read_inode(NevfsVolume* vol, uint32_t ino, NevfsInode* out) {
    if (ino < 1 || ino > vol->inodes_count) return -1;

    uint32_t group = (ino - 1) / vol->inodes_per_group;
    uint32_t index = (ino - 1) % vol->inodes_per_group;

    if (group >= vol->num_groups) return -1;

    uint32_t table_start = vol->gdt[group].bg_inode_table;
    uint32_t inodes_per_block = NEVFS_BLOCK_SIZE / vol->inode_size;
    uint32_t block_offset = index / inodes_per_block;
    uint32_t offset_in_block = (index % inodes_per_block) * vol->inode_size;

    uint8_t* buf = (uint8_t*)kmalloc(NEVFS_BLOCK_SIZE);
    if (!buf) return -1;

    if (nevfs_read_block(vol, table_start + block_offset, buf) < 0) {
        kfree(buf);
        return -1;
    }

    memcpy(out, buf + offset_in_block, sizeof(NevfsInode));
    kfree(buf);
    return 0;
}

static int nevfs_write_inode(NevfsVolume* vol, uint32_t ino, const NevfsInode* inode) {
    if (ino < 1 || ino > vol->inodes_count) return -1;

    uint32_t group = (ino - 1) / vol->inodes_per_group;
    uint32_t index = (ino - 1) % vol->inodes_per_group;

    if (group >= vol->num_groups) return -1;

    uint32_t table_start = vol->gdt[group].bg_inode_table;
    uint32_t inodes_per_block = NEVFS_BLOCK_SIZE / vol->inode_size;
    uint32_t block_offset = index / inodes_per_block;
    uint32_t offset_in_block = (index % inodes_per_block) * vol->inode_size;

    uint8_t* buf = (uint8_t*)kmalloc(NEVFS_BLOCK_SIZE);
    if (!buf) return -1;

    // Read-modify-write
    if (nevfs_read_block(vol, table_start + block_offset, buf) < 0) {
        kfree(buf);
        return -1;
    }

    memcpy(buf + offset_in_block, inode, sizeof(NevfsInode));

    if (nevfs_write_block(vol, table_start + block_offset, buf) < 0) {
        kfree(buf);
        return -1;
    }

    kfree(buf);
    return 0;
}

// ============================================================================
// Bitmap helpers
// ============================================================================

// Get a bit from a bitmap block (bit index within the block)
static int bitmap_get(NevfsVolume* vol, uint32_t bitmap_block, uint32_t bit_index) {
    uint8_t* buf = (uint8_t*)kmalloc(NEVFS_BLOCK_SIZE);
    if (!buf) return -1;
    if (nevfs_read_block(vol, bitmap_block, buf) < 0) { kfree(buf); return -1; }

    uint32_t byte_idx = bit_index / 8;
    uint32_t bit_off = bit_index % 8;
    int val = (buf[byte_idx] >> bit_off) & 1;
    kfree(buf);
    return val;
}

// Set a bit in a bitmap block (returns previous value)
static int bitmap_set(NevfsVolume* vol, uint32_t bitmap_block, uint32_t bit_index) {
    uint8_t* buf = (uint8_t*)kmalloc(NEVFS_BLOCK_SIZE);
    if (!buf) return -1;
    if (nevfs_read_block(vol, bitmap_block, buf) < 0) { kfree(buf); return -1; }

    uint32_t byte_idx = bit_index / 8;
    uint32_t bit_off = bit_index % 8;
    int prev = (buf[byte_idx] >> bit_off) & 1;
    buf[byte_idx] |= (1 << bit_off);

    if (nevfs_write_block(vol, bitmap_block, buf) < 0) { kfree(buf); return -1; }
    kfree(buf);
    return prev;
}

// Clear a bit in a bitmap block (returns previous value)
static int bitmap_clear(NevfsVolume* vol, uint32_t bitmap_block, uint32_t bit_index) {
    uint8_t* buf = (uint8_t*)kmalloc(NEVFS_BLOCK_SIZE);
    if (!buf) return -1;
    if (nevfs_read_block(vol, bitmap_block, buf) < 0) { kfree(buf); return -1; }

    uint32_t byte_idx = bit_index / 8;
    uint32_t bit_off = bit_index % 8;
    int prev = (buf[byte_idx] >> bit_off) & 1;
    buf[byte_idx] &= ~(1 << bit_off);

    if (nevfs_write_block(vol, bitmap_block, buf) < 0) { kfree(buf); return -1; }
    kfree(buf);
    return prev;
}

// ============================================================================
// Block allocation
// ============================================================================

// Allocate a data block. Returns block number or 0 on failure.
static uint32_t nevfs_alloc_block(NevfsVolume* vol) {
    uint64_t irq = spinlock_acquire_irqsave(&vol->lock);

    for (uint32_t g = 0; g < vol->num_groups; g++) {
        if (vol->gdt[g].bg_free_blocks == 0) continue;

        uint32_t bmb_block = vol->gdt[g].bg_block_bitmap;
        uint32_t max_bits = vol->blocks_per_group;
        uint64_t group_start = (uint64_t)vol->first_data_block
                             + (uint64_t)g * vol->blocks_per_group;
        if (group_start >= vol->blocks_count) continue;
        if (group_start + max_bits > vol->blocks_count) {
            max_bits = (uint32_t)(vol->blocks_count - group_start);
        }

        for (uint32_t bit = 0; bit < max_bits; bit++) {
            int val = bitmap_get(vol, bmb_block, bit);
            if (val < 0) { spinlock_release(&vol->lock); spinlock_irq_restore(irq); return 0; }
            if (val == 0) {
                bitmap_set(vol, bmb_block, bit);
                vol->gdt[g].bg_free_blocks--;
                vol->sb.s_free_blocks--;
                if (nevfs_write_group_desc(vol, g) < 0
                    || nevfs_write_sb(vol) < 0) {
                    spinlock_release(&vol->lock);
                    spinlock_irq_restore(irq);
                    return 0;
                }

                uint32_t block_num = (uint32_t)group_start + bit;
                // Zero the newly allocated block
                uint8_t* zero = (uint8_t*)kmalloc(NEVFS_BLOCK_SIZE);
                if (zero) {
                    memset(zero, 0, NEVFS_BLOCK_SIZE);
                    nevfs_write_block(vol, block_num, zero);
                    kfree(zero);
                }
                spinlock_release(&vol->lock);
                spinlock_irq_restore(irq);
                return block_num;
            }
        }
    }

    spinlock_release(&vol->lock);
    spinlock_irq_restore(irq);
    return 0; // No free blocks
}

static void nevfs_free_block(NevfsVolume* vol, uint32_t block_num) {
    if (block_num < vol->first_data_block) return;

    uint64_t irq = spinlock_acquire_irqsave(&vol->lock);

    uint32_t rel = block_num - vol->first_data_block;
    uint32_t g = rel / vol->blocks_per_group;
    uint32_t bit = rel % vol->blocks_per_group;

    if (g >= vol->num_groups) { spinlock_release(&vol->lock); spinlock_irq_restore(irq); return; }

    bitmap_clear(vol, vol->gdt[g].bg_block_bitmap, bit);
    vol->gdt[g].bg_free_blocks++;
    vol->sb.s_free_blocks++;

    nevfs_write_group_desc(vol, g);
    nevfs_write_sb(vol);

    spinlock_release(&vol->lock);
    spinlock_irq_restore(irq);
}

// ============================================================================
// Inode allocation
// ============================================================================

static uint32_t nevfs_alloc_inode(NevfsVolume* vol) {
    uint64_t irq = spinlock_acquire_irqsave(&vol->lock);

    for (uint32_t g = 0; g < vol->num_groups; g++) {
        if (vol->gdt[g].bg_free_inodes == 0) continue;

        uint32_t imb_block = vol->gdt[g].bg_inode_bitmap;
        uint32_t max_bits = vol->inodes_per_group;
        uint32_t total_inos_from_start = g * vol->inodes_per_group;
        if (total_inos_from_start + max_bits > vol->inodes_count) {
            max_bits = vol->inodes_count - total_inos_from_start;
        }

        for (uint32_t bit = 0; bit < max_bits; bit++) {
            int val = bitmap_get(vol, imb_block, bit);
            if (val < 0) { spinlock_release(&vol->lock); spinlock_irq_restore(irq); return 0; }
            if (val == 0) {
                bitmap_set(vol, imb_block, bit);
                vol->gdt[g].bg_free_inodes--;
                vol->sb.s_free_inodes--;

                if (nevfs_write_group_desc(vol, g) < 0
                    || nevfs_write_sb(vol) < 0) {
                    spinlock_release(&vol->lock);
                    spinlock_irq_restore(irq);
                    return 0;
                }

                uint32_t ino = total_inos_from_start + bit + 1; // 1-based
                spinlock_release(&vol->lock);
                spinlock_irq_restore(irq);
                return ino;
            }
        }
    }

    spinlock_release(&vol->lock);
    spinlock_irq_restore(irq);
    return 0;
}

static void nevfs_free_inode_num(NevfsVolume* vol, uint32_t ino) {
    if (ino < 1) return;

    uint64_t irq = spinlock_acquire_irqsave(&vol->lock);

    uint32_t g = (ino - 1) / vol->inodes_per_group;
    uint32_t bit = (ino - 1) % vol->inodes_per_group;

    if (g >= vol->num_groups) { spinlock_release(&vol->lock); spinlock_irq_restore(irq); return; }

    bitmap_clear(vol, vol->gdt[g].bg_inode_bitmap, bit);
    vol->gdt[g].bg_free_inodes++;
    vol->sb.s_free_inodes++;

    nevfs_write_group_desc(vol, g);
    nevfs_write_sb(vol);

    spinlock_release(&vol->lock);
    spinlock_irq_restore(irq);
}

// ============================================================================
// Permission checks
// ============================================================================

static int nevfs_check_access(const NevfsInode* ino, uint16_t euid, uint16_t egid,
                               const uint16_t* groups, uint8_t ngroups, int want) {
    uint16_t mode = ino->i_mode;

    // Root bypasses DAC, but a regular file still needs at least one execute
    // bit before it can be treated as a program.
    if (euid == 0) {
        uint16_t any_exec = NEVFS_S_IXUSR | NEVFS_S_IXGRP | NEVFS_S_IXOTH;
        if ((want & NEVFS_ACCESS_EXEC)
            && (mode & NEVFS_S_IFMT) == NEVFS_S_IFREG
            && (mode & any_exec) == 0) {
            return -1;
        }
        return 0;
    }

    if (euid == ino->i_uid) {
        // Owner checks
        if ((want & NEVFS_ACCESS_READ) && !(mode & NEVFS_S_IRUSR)) return -1;
        if ((want & NEVFS_ACCESS_WRITE) && !(mode & NEVFS_S_IWUSR)) return -1;
        if ((want & NEVFS_ACCESS_EXEC) && !(mode & NEVFS_S_IXUSR)) return -1;
    } else {
        // Check primary gid AND supplementary groups
        int in_group = 0;
        if (egid == ino->i_gid) in_group = 1;
        for (int i = 0; i < ngroups && !in_group; i++) {
            if (groups[i] == ino->i_gid) in_group = 1;
        }
        if (in_group) {
            // Group checks
            if ((want & NEVFS_ACCESS_READ) && !(mode & NEVFS_S_IRGRP)) return -1;
            if ((want & NEVFS_ACCESS_WRITE) && !(mode & NEVFS_S_IWGRP)) return -1;
            if ((want & NEVFS_ACCESS_EXEC) && !(mode & NEVFS_S_IXGRP)) return -1;
        } else {
            // Other checks
            if ((want & NEVFS_ACCESS_READ) && !(mode & NEVFS_S_IROTH)) return -1;
            if ((want & NEVFS_ACCESS_WRITE) && !(mode & NEVFS_S_IWOTH)) return -1;
            if ((want & NEVFS_ACCESS_EXEC) && !(mode & NEVFS_S_IXOTH)) return -1;
        }
    }

    return 0;
}

// Get the current thread's effective credentials
static void nevfs_getCallerIds(uint16_t* euid, uint16_t* egid,
                                const uint16_t** groups, uint8_t* ngroups) {
    NevaThread* current = scheduler_current_thread();
    if (current) {
        *euid = current->euid;
        *egid = current->egid;
        *groups = current->groups;
        *ngroups = current->ngroups;
    } else {
        *euid = 0;
        *egid = 0;
        *groups = NULL;
        *ngroups = 0;
    }
}

// Forward declarations
static int nevfs_read_symlink(NevfsVolume* vol, const NevfsInode* ino,
                              char* target, uint32_t max_len);
static int nevfs_resolve_path(NevfsVolume* vol, const char* path,
                              uint32_t* out_ino, NevfsInode* out_inode,
                              int depth);

// ============================================================================
// Block mapping — direct / indirect / double-indirect
// ============================================================================

// Get the physical block number for a logical block of a file.
// Returns 0 if the block is not allocated (hole).
static uint32_t nevfs_get_block(NevfsVolume* vol, const NevfsInode* ino,
                                uint32_t logical) {
    if (logical < 12) {
        return ino->i_block[logical];
    }

    uint32_t ptrs = NEVFS_BLOCK_SIZE / 4; // 1024

    if (logical < 12 + ptrs) {
        // Single indirect
        uint32_t ind_block = ino->i_block[NEVFS_IND_BLOCK];
        if (!ind_block) return 0;

        uint32_t* buf = (uint32_t*)kmalloc(NEVFS_BLOCK_SIZE);
        if (!buf) return 0;
        if (nevfs_read_block(vol, ind_block, buf) < 0) { kfree(buf); return 0; }

        uint32_t result = buf[logical - 12];
        kfree(buf);
        return result;
    }

    // Double indirect
    uint32_t dind_block = ino->i_block[NEVFS_DIND_BLOCK];
    if (!dind_block) return 0;

    uint32_t dind_index = (logical - 12 - ptrs) / ptrs;
    uint32_t ind_index = (logical - 12 - ptrs) % ptrs;

    uint32_t* dind_buf = (uint32_t*)kmalloc(NEVFS_BLOCK_SIZE);
    if (!dind_buf) return 0;
    if (nevfs_read_block(vol, dind_block, dind_buf) < 0) { kfree(dind_buf); return 0; }

    uint32_t ind_block = dind_buf[dind_index];
    kfree(dind_buf);
    if (!ind_block) return 0;

    uint32_t* ind_buf = (uint32_t*)kmalloc(NEVFS_BLOCK_SIZE);
    if (!ind_buf) return 0;
    if (nevfs_read_block(vol, ind_block, ind_buf) < 0) { kfree(ind_buf); return 0; }

    uint32_t result = ind_buf[ind_index];
    kfree(ind_buf);
    return result;
}

// Allocate a block for a logical offset in a file. Writes updated inode.
static uint32_t nevfs_alloc_file_block(NevfsVolume* vol, NevfsInode* ino,
                                       uint32_t ino_num, uint32_t logical) {
    // Check if already allocated
    uint32_t existing = nevfs_get_block(vol, ino, logical);
    if (existing) return existing;

    uint32_t ptrs = NEVFS_BLOCK_SIZE / 4; // 1024

    if (logical < 12) {
        // Direct block
        uint32_t blk = nevfs_alloc_block(vol);
        if (!blk) return 0;
        ino->i_block[logical] = blk;
        ino->i_blocks += (NEVFS_BLOCK_SIZE / 512);
        nevfs_write_inode(vol, ino_num, ino);
        return blk;
    }

    if (logical < 12 + ptrs) {
        // Single indirect
        uint32_t ind_index = logical - 12;

        if (!ino->i_block[NEVFS_IND_BLOCK]) {
            uint32_t ind = nevfs_alloc_block(vol);
            if (!ind) return 0;
            ino->i_block[NEVFS_IND_BLOCK] = ind;
            ino->i_blocks += (NEVFS_BLOCK_SIZE / 512);
        }

        uint32_t* ind_buf = (uint32_t*)kmalloc(NEVFS_BLOCK_SIZE);
        if (!ind_buf) return 0;
        if (nevfs_read_block(vol, ino->i_block[NEVFS_IND_BLOCK], ind_buf) < 0) {
            kfree(ind_buf); return 0;
        }

        uint32_t blk = nevfs_alloc_block(vol);
        if (!blk) { kfree(ind_buf); return 0; }

        ind_buf[ind_index] = blk;
        nevfs_write_block(vol, ino->i_block[NEVFS_IND_BLOCK], ind_buf);
        ino->i_blocks += (NEVFS_BLOCK_SIZE / 512);
        nevfs_write_inode(vol, ino_num, ino);
        kfree(ind_buf);
        return blk;
    }

    // Double indirect
    uint32_t dind_index = (logical - 12 - ptrs) / ptrs;
    uint32_t ind_index = (logical - 12 - ptrs) % ptrs;

    if (!ino->i_block[NEVFS_DIND_BLOCK]) {
        uint32_t dind = nevfs_alloc_block(vol);
        if (!dind) return 0;
        ino->i_block[NEVFS_DIND_BLOCK] = dind;
        ino->i_blocks += (NEVFS_BLOCK_SIZE / 512);
    }

    uint32_t* dind_buf = (uint32_t*)kmalloc(NEVFS_BLOCK_SIZE);
    if (!dind_buf) return 0;
    if (nevfs_read_block(vol, ino->i_block[NEVFS_DIND_BLOCK], dind_buf) < 0) {
        kfree(dind_buf); return 0;
    }

    if (!dind_buf[dind_index]) {
        uint32_t ind = nevfs_alloc_block(vol);
        if (!ind) { kfree(dind_buf); return 0; }
        dind_buf[dind_index] = ind;
        nevfs_write_block(vol, ino->i_block[NEVFS_DIND_BLOCK], dind_buf);
        ino->i_blocks += (NEVFS_BLOCK_SIZE / 512);
    }

    uint32_t ind_block = dind_buf[dind_index];
    kfree(dind_buf);

    uint32_t* ind_buf = (uint32_t*)kmalloc(NEVFS_BLOCK_SIZE);
    if (!ind_buf) return 0;
    if (nevfs_read_block(vol, ind_block, ind_buf) < 0) {
        kfree(ind_buf); return 0;
    }

    uint32_t blk = nevfs_alloc_block(vol);
    if (!blk) { kfree(ind_buf); return 0; }

    ind_buf[ind_index] = blk;
    nevfs_write_block(vol, ind_block, ind_buf);
    ino->i_blocks += (NEVFS_BLOCK_SIZE / 512);
    nevfs_write_inode(vol, ino_num, ino);
    kfree(ind_buf);
    return blk;
}

// Free all blocks used by an inode
static void nevfs_free_inode_blocks(NevfsVolume* vol, NevfsInode* ino) {
    uint32_t ptrs = NEVFS_BLOCK_SIZE / 4;

    // Free direct blocks
    for (int i = 0; i < 12; i++) {
        if (ino->i_block[i]) {
            nevfs_free_block(vol, ino->i_block[i]);
            ino->i_block[i] = 0;
        }
    }

    // Free single indirect
    if (ino->i_block[NEVFS_IND_BLOCK]) {
        uint32_t* buf = (uint32_t*)kmalloc(NEVFS_BLOCK_SIZE);
        if (buf) {
            if (nevfs_read_block(vol, ino->i_block[NEVFS_IND_BLOCK], buf) >= 0) {
                for (uint32_t i = 0; i < ptrs; i++) {
                    if (buf[i]) nevfs_free_block(vol, buf[i]);
                }
            }
            kfree(buf);
        }
        nevfs_free_block(vol, ino->i_block[NEVFS_IND_BLOCK]);
        ino->i_block[NEVFS_IND_BLOCK] = 0;
    }

    // Free double indirect
    if (ino->i_block[NEVFS_DIND_BLOCK]) {
        uint32_t* dind_buf = (uint32_t*)kmalloc(NEVFS_BLOCK_SIZE);
        if (dind_buf) {
            if (nevfs_read_block(vol, ino->i_block[NEVFS_DIND_BLOCK], dind_buf) >= 0) {
                for (uint32_t i = 0; i < ptrs; i++) {
                    if (dind_buf[i]) {
                        uint32_t* ind_buf = (uint32_t*)kmalloc(NEVFS_BLOCK_SIZE);
                        if (ind_buf) {
                            if (nevfs_read_block(vol, dind_buf[i], ind_buf) >= 0) {
                                for (uint32_t j = 0; j < ptrs; j++) {
                                    if (ind_buf[j]) nevfs_free_block(vol, ind_buf[j]);
                                }
                            }
                            kfree(ind_buf);
                        }
                        nevfs_free_block(vol, dind_buf[i]);
                    }
                }
            }
            kfree(dind_buf);
        }
        nevfs_free_block(vol, ino->i_block[NEVFS_DIND_BLOCK]);
        ino->i_block[NEVFS_DIND_BLOCK] = 0;
    }

    ino->i_blocks = 0;
}

// ============================================================================
// Directory operations
// ============================================================================

static int nevfs_dir_entry_valid(const NevfsVolume* vol,
                                 const NevfsDirEntry* entry,
                                 uint32_t remaining) {
    return remaining >= sizeof(NevfsDirEntry)
        && entry->d_rec_len >= sizeof(NevfsDirEntry)
        && (entry->d_rec_len & 3U) == 0
        && entry->d_rec_len <= remaining
        && entry->d_name_len <= entry->d_rec_len - sizeof(NevfsDirEntry)
        && (entry->d_inode == 0 || entry->d_inode <= vol->inodes_count);
}

// Callback for directory scanning: returns 0 to continue, 1 to stop (found)
typedef int (*dir_callback)(const NevfsDirEntry* entry, const char* name, void* ctx);

// Scan all directory entries, calling cb for each. Returns 0 or first non-zero cb return.
static int nevfs_scan_dir(NevfsVolume* vol, const NevfsInode* dir_ino, dir_callback cb,
                          void* ctx) {
    if ((dir_ino->i_mode & NEVFS_S_IFMT) != NEVFS_S_IFDIR) return -1;

    uint32_t dir_size = dir_ino->i_size;
    uint32_t offset = 0;

    while (offset < dir_size) {
        uint32_t logical = offset / NEVFS_BLOCK_SIZE;
        uint32_t block_off = offset % NEVFS_BLOCK_SIZE;

        uint32_t phys = nevfs_get_block(vol, dir_ino, logical);
        if (!phys) break;

        uint8_t* buf = (uint8_t*)kmalloc(NEVFS_BLOCK_SIZE);
        if (!buf) return -1;
        if (nevfs_read_block(vol, phys, buf) < 0) { kfree(buf); return -1; }

        while (block_off < NEVFS_BLOCK_SIZE && offset < dir_size) {
            NevfsDirEntry* entry = (NevfsDirEntry*)(buf + block_off);

            if (!nevfs_dir_entry_valid(vol, entry,
                                       NEVFS_BLOCK_SIZE - block_off)) {
                kfree(buf);
                return -1;
            }

            if (entry->d_inode != 0) {
                // Extract name
                char name[256];
                uint32_t name_len = entry->d_name_len;
                if (name_len > 255) name_len = 255;
                memcpy(name, (const char*)entry + sizeof(NevfsDirEntry), name_len);
                name[name_len] = '\0';

                int result = cb(entry, name, ctx);
                if (result != 0) { kfree(buf); return result; }
            }

            offset += entry->d_rec_len;
            block_off += entry->d_rec_len;
        }

        kfree(buf);
    }

    return 0;
}

// Context for lookup
typedef struct {
    const char* target;
    uint32_t    found_ino;
    NevfsInode  found_inode;
    int         found;
    uint8_t     found_type;
} LookupCtx;

static int lookup_cb(const NevfsDirEntry* entry, const char* name, void* ctx) {
    (void)entry;
    LookupCtx* lc = (LookupCtx*)ctx;
    if (strcmp(name, lc->target) == 0) {
        lc->found = 1;
        lc->found_ino = entry->d_inode;
        lc->found_type = entry->d_file_type;
        return 1; // Stop scanning
    }
    return 0;
}

// Find a named entry in a directory. Returns 0 if found, -1 if not.
static int nevfs_dir_lookup(NevfsVolume* vol, const NevfsInode* dir_ino,
                            const char* name, uint32_t* out_ino, NevfsInode* out_inode,
                            uint8_t* out_type) {
    LookupCtx ctx;
    ctx.target = name;
    ctx.found = 0;
    ctx.found_ino = 0;
    ctx.found_type = 0;

    int rc = nevfs_scan_dir(vol, dir_ino, lookup_cb, &ctx);
    if (rc < 0) return -1;
    if (!ctx.found) return -1;

    if (nevfs_read_inode(vol, ctx.found_ino, out_inode) < 0) return -1;

    if (out_ino) *out_ino = ctx.found_ino;
    if (out_type) *out_type = ctx.found_type;
    return 0;
}

// Add an entry to a directory
static int nevfs_dir_add_entry(NevfsVolume* vol, uint32_t dir_ino_num,
                               NevfsInode* dir_ino, const char* name,
                               uint32_t target_ino, uint8_t type) {
    uint32_t name_len = (uint32_t)strlen(name);
    if (name_len > NEVFS_NAME_MAX) return -1;

    // Record length: 8-byte header + name, rounded up to 4-byte alignment
    uint32_t rec_len = (sizeof(NevfsDirEntry) + name_len + 3) & ~3;

    // Try to find space in existing directory blocks
    uint32_t dir_size = dir_ino->i_size;
    uint32_t offset = 0;

    while (offset < dir_size) {
        uint32_t logical = offset / NEVFS_BLOCK_SIZE;
        uint32_t phys = nevfs_get_block(vol, dir_ino, logical);
        if (!phys) break;

        uint8_t* buf = (uint8_t*)kmalloc(NEVFS_BLOCK_SIZE);
        if (!buf) return -1;
        if (nevfs_read_block(vol, phys, buf) < 0) { kfree(buf); return -1; }

        uint32_t scan_off = offset % NEVFS_BLOCK_SIZE;
        while (scan_off < NEVFS_BLOCK_SIZE && (offset + (scan_off - (offset % NEVFS_BLOCK_SIZE))) < dir_size) {
            NevfsDirEntry* entry = (NevfsDirEntry*)(buf + scan_off);
            if (!nevfs_dir_entry_valid(vol, entry,
                                       NEVFS_BLOCK_SIZE - scan_off)) {
                kfree(buf);
                return -1;
            }

            // Check if this deleted entry has enough space
            if (entry->d_inode == 0 && entry->d_rec_len >= rec_len) {
                entry->d_inode = target_ino;
                entry->d_name_len = (uint8_t)name_len;
                entry->d_file_type = type;
                memcpy((char*)entry + sizeof(NevfsDirEntry), name, name_len);
                nevfs_write_block(vol, phys, buf);
                kfree(buf);
                return 0;
            }

            // Check if the last entry has excess space we can split
            uint32_t min_rec = (sizeof(NevfsDirEntry) + entry->d_name_len + 3) & ~3;
            if (entry->d_rec_len > min_rec + rec_len && entry->d_inode != 0) {
                // Split this entry
                uint32_t old_rec = entry->d_rec_len;
                entry->d_rec_len = (uint16_t)min_rec;

                NevfsDirEntry* new_entry = (NevfsDirEntry*)(buf + scan_off + min_rec);
                new_entry->d_inode = target_ino;
                new_entry->d_rec_len = (uint16_t)(old_rec - min_rec);
                new_entry->d_name_len = (uint8_t)name_len;
                new_entry->d_file_type = type;
                memcpy((char*)new_entry + sizeof(NevfsDirEntry), name, name_len);

                nevfs_write_block(vol, phys, buf);
                kfree(buf);
                return 0;
            }

            scan_off += entry->d_rec_len;
        }
        kfree(buf);

        offset += NEVFS_BLOCK_SIZE;
        if (offset > dir_size) offset = dir_size;
    }

    // No space found — extend the directory by one block
    uint32_t new_logical = dir_size / NEVFS_BLOCK_SIZE;
    uint32_t new_block = nevfs_alloc_file_block(vol, dir_ino, dir_ino_num, new_logical);
    if (!new_block) return -1;

    // Write the new entry at the start of the new block
    uint8_t* new_buf = (uint8_t*)kmalloc(NEVFS_BLOCK_SIZE);
    if (!new_buf) return -1;
    memset(new_buf, 0, NEVFS_BLOCK_SIZE);

    NevfsDirEntry* new_entry = (NevfsDirEntry*)new_buf;
    new_entry->d_inode = target_ino;
    new_entry->d_rec_len = (uint16_t)NEVFS_BLOCK_SIZE; // Spans rest of block
    new_entry->d_name_len = (uint8_t)name_len;
    new_entry->d_file_type = type;
    memcpy(new_buf + sizeof(NevfsDirEntry), name, name_len);

    nevfs_write_block(vol, new_block, new_buf);
    kfree(new_buf);

    // Update directory size
    dir_ino->i_size = (new_logical + 1) * NEVFS_BLOCK_SIZE;
    dir_ino->i_mtime = nevfs_now();
    dir_ino->i_ctime = nevfs_now();
    nevfs_write_inode(vol, dir_ino_num, dir_ino);

    return 0;
}

// Remove a named entry from a directory (mark as deleted, coalesce)
static int nevfs_dir_remove_entry(NevfsVolume* vol, uint32_t dir_ino_num,
                                  NevfsInode* dir_ino, const char* name) {
    uint32_t dir_size = dir_ino->i_size;
    uint32_t offset = 0;

    while (offset < dir_size) {
        uint32_t logical = offset / NEVFS_BLOCK_SIZE;
        uint32_t phys = nevfs_get_block(vol, dir_ino, logical);
        if (!phys) break;

        uint8_t* buf = (uint8_t*)kmalloc(NEVFS_BLOCK_SIZE);
        if (!buf) return -1;
        if (nevfs_read_block(vol, phys, buf) < 0) { kfree(buf); return -1; }

        uint32_t block_base = offset;
        uint32_t scan_off = 0;
        int dirty = 0;

        while (scan_off < NEVFS_BLOCK_SIZE) {
            NevfsDirEntry* entry = (NevfsDirEntry*)(buf + scan_off);
            if (!nevfs_dir_entry_valid(vol, entry,
                                       NEVFS_BLOCK_SIZE - scan_off)) {
                kfree(buf);
                return -1;
            }

            if (entry->d_inode != 0) {
                char entry_name[256];
                uint32_t nlen = entry->d_name_len;
                if (nlen > 255) nlen = 255;
                memcpy(entry_name, (const char*)entry + sizeof(NevfsDirEntry), nlen);
                entry_name[nlen] = '\0';

                if (strcmp(entry_name, name) == 0) {
                    // Found the entry — mark deleted
                    entry->d_inode = 0;
                    dirty = 1;

                    // Coalesce with next entry if also deleted
                    uint32_t next_off = scan_off + entry->d_rec_len;
                    if (next_off < NEVFS_BLOCK_SIZE) {
                        NevfsDirEntry* next = (NevfsDirEntry*)(buf + next_off);
                        if (nevfs_dir_entry_valid(vol, next,
                                                  NEVFS_BLOCK_SIZE - next_off)
                            && next->d_inode == 0) {
                            entry->d_rec_len += next->d_rec_len;
                        }
                    }

                    nevfs_write_block(vol, phys, buf);
                    kfree(buf);

                    // Update timestamps
                    dir_ino->i_mtime = nevfs_now();
                    dir_ino->i_ctime = nevfs_now();
                    nevfs_write_inode(vol, dir_ino_num, dir_ino);
                    return 0;
                }
            }

            scan_off += entry->d_rec_len;
            if (block_base + scan_off >= dir_size) break;
        }

        if (dirty) nevfs_write_block(vol, phys, buf);
        kfree(buf);
        offset = block_base + NEVFS_BLOCK_SIZE;
    }

    return -1; // Not found
}

// ============================================================================
// Path resolution
// ============================================================================

// Resolve a path to parent directory + last component name
static int nevfs_resolve_parent(NevfsVolume* vol, const char* path,
                                uint32_t* dir_ino, NevfsInode* dir_inode,
                                char* name_out, uint32_t name_max) {
    // Find last '/'
    int last_slash = -1;
    int len = 0;
    while (path[len] && len < 1024) {
        if (path[len] == '/') last_slash = len;
        len++;
    }

    if (last_slash < 0) {
        // No slash — parent is root
        if (nevfs_read_inode(vol, NEVFS_ROOT_INO, dir_inode) < 0) return -1;
        *dir_ino = NEVFS_ROOT_INO;
        // Copy entire path as name
        uint32_t nlen = (uint32_t)len;
        if (nlen >= name_max) nlen = name_max - 1;
        memcpy(name_out, path, nlen);
        name_out[nlen] = '\0';
        return 0;
    }

    // Extract last component
    const char* leaf = path + last_slash + 1;
    uint32_t leaf_len = (uint32_t)strlen(leaf);
    if (leaf_len == 0) return -1;
    if (leaf_len >= name_max) leaf_len = name_max - 1;
    memcpy(name_out, leaf, leaf_len);
    name_out[leaf_len] = '\0';

    // Resolve parent path
    char parent_path[1024];
    uint32_t parent_len = (uint32_t)last_slash;
    if (parent_len == 0) {
        // Parent is root
        if (nevfs_read_inode(vol, NEVFS_ROOT_INO, dir_inode) < 0) return -1;
        *dir_ino = NEVFS_ROOT_INO;
        return 0;
    }

    memcpy(parent_path, path, parent_len);
    parent_path[parent_len] = '\0';

    return nevfs_resolve_path(vol, parent_path, dir_ino, dir_inode, 0);
}

static int nevfs_resolve_path(NevfsVolume* vol, const char* path,
                              uint32_t* out_ino, NevfsInode* out_inode,
                              int depth) {
    if (depth > NEVFS_SYMLINK_MAX) return -1;

    // Skip leading '/'
    while (*path == '/') path++;
    if (*path == '\0') {
        // Root
        if (nevfs_read_inode(vol, NEVFS_ROOT_INO, out_inode) < 0) return -1;
        if (out_ino) *out_ino = NEVFS_ROOT_INO;
        return 0;
    }

    // Walk component by component from root
    uint32_t cur_ino = NEVFS_ROOT_INO;
    NevfsInode cur_inode;
    if (nevfs_read_inode(vol, cur_ino, &cur_inode) < 0) return -1;

    const char* p = path;
    while (*p) {
        // Skip slashes
        while (*p == '/') p++;
        if (*p == '\0') break;

        // Extract next component
        const char* start = p;
        while (*p && *p != '/') p++;
        uint32_t comp_len = (uint32_t)(p - start);

        char component[256];
        if (comp_len > 255) return -1;
        memcpy(component, start, comp_len);
        component[comp_len] = '\0';

        // Current must be a directory
        if ((cur_inode.i_mode & NEVFS_S_IFMT) != NEVFS_S_IFDIR) return -1;

        // Check execute permission on intermediate directory
        uint16_t caller_euid, caller_egid;
        const uint16_t* caller_groups;
        uint8_t caller_ngroups;
        nevfs_getCallerIds(&caller_euid, &caller_egid, &caller_groups, &caller_ngroups);
        if (nevfs_check_access(&cur_inode, caller_euid, caller_egid,
                               caller_groups, caller_ngroups, NEVFS_ACCESS_EXEC) < 0)
            return -1;

        // Lookup in directory
        uint32_t child_ino;
        NevfsInode child_inode;
        uint8_t child_type;

        if (nevfs_dir_lookup(vol, &cur_inode, component,
                             &child_ino, &child_inode, &child_type) < 0) {
            return -1; // Not found
        }

        // Follow symlinks
        if ((child_inode.i_mode & NEVFS_S_IFMT) == NEVFS_S_IFLNK) {
            char target[1024];
            if (nevfs_read_symlink(vol, &child_inode, target, sizeof(target)) < 0)
                return -1;

            // Resolve the symlink target
            if (target[0] == '/') {
                // Absolute symlink — restart from root
                if (nevfs_resolve_path(vol, target, &child_ino, &child_inode,
                                       depth + 1) < 0)
                    return -1;
            } else {
                // Relative symlink — resolve from current directory
                // Build the remaining path after the symlink component
                const char* remaining = p; // Points to '/' or '\0' after symlink
                char full_target[1024];
                uint32_t tlen = (uint32_t)strlen(target);
                uint32_t rlen = (uint32_t)strlen(remaining);
                if (tlen + rlen >= sizeof(full_target)) return -1;
                memcpy(full_target, target, tlen);
                memcpy(full_target + tlen, remaining, rlen);
                full_target[tlen + rlen] = '\0';

                // Resolve from the current directory (cur_ino)
                // We need a helper that resolves from a given directory
                // For simplicity, re-resolve the full path with the symlink expanded
                // TODO: optimize by resolving from cur_ino instead of root
                if (nevfs_resolve_path(vol, full_target, &child_ino, &child_inode,
                                       depth + 1) < 0)
                    return -1;
            }
        }

        cur_ino = child_ino;
        cur_inode = child_inode;
    }

    if (out_ino) *out_ino = cur_ino;
    *out_inode = cur_inode;
    return 0;
}

// ============================================================================
// Symlink reading
// ============================================================================

static int nevfs_read_symlink(NevfsVolume* vol, const NevfsInode* ino,
                              char* target, uint32_t max_len) {
    // Inline symlink: stored in i_block area (56 bytes)
    if (ino->i_size <= 56) {
        uint32_t len = ino->i_size;
        if (len >= max_len) len = max_len - 1;
        memcpy(target, ino->i_block, len);
        target[len] = '\0';
        return 0;
    }

    // Data-block symlink
    uint32_t blocks_needed = (ino->i_size + NEVFS_BLOCK_SIZE - 1) / NEVFS_BLOCK_SIZE;
    uint32_t copied = 0;

    for (uint32_t i = 0; i < blocks_needed && copied < max_len - 1; i++) {
        uint32_t phys = nevfs_get_block(vol, ino, i);
        if (!phys) break;

        uint8_t* buf = (uint8_t*)kmalloc(NEVFS_BLOCK_SIZE);
        if (!buf) break;
        if (nevfs_read_block(vol, phys, buf) < 0) { kfree(buf); break; }

        uint32_t to_copy = NEVFS_BLOCK_SIZE;
        if (to_copy > ino->i_size - i * NEVFS_BLOCK_SIZE)
            to_copy = ino->i_size - i * NEVFS_BLOCK_SIZE;
        if (copied + to_copy > max_len - 1)
            to_copy = max_len - 1 - copied;

        memcpy(target + copied, buf, to_copy);
        copied += to_copy;
        kfree(buf);
    }

    target[copied] = '\0';
    return 0;
}

// ============================================================================
// File I/O
// ============================================================================

static int nevfs_file_read_internal(NevfsVolume* vol, NevfsInode* ino,
                                    uint64_t* position, char* buffer, uint32_t size) {
    if (*position >= ino->i_size) return 0;

    uint32_t remaining = (uint32_t)(ino->i_size - *position);
    if (size > remaining) size = remaining;

    uint32_t done = 0;
    while (done < size) {
        uint32_t logical = (uint32_t)((*position + done) / NEVFS_BLOCK_SIZE);
        uint32_t block_off = (uint32_t)((*position + done) % NEVFS_BLOCK_SIZE);
        uint32_t to_copy = NEVFS_BLOCK_SIZE - block_off;
        if (to_copy > size - done) to_copy = size - done;

        uint32_t phys = nevfs_get_block(vol, ino, logical);
        if (!phys) {
            // Hole — fill with zeros
            memset(buffer + done, 0, to_copy);
        } else {
            uint8_t* buf = (uint8_t*)kmalloc(NEVFS_BLOCK_SIZE);
            if (!buf) break;
            if (nevfs_read_block(vol, phys, buf) < 0) { kfree(buf); break; }
            memcpy(buffer + done, buf + block_off, to_copy);
            kfree(buf);
        }

        done += to_copy;
    }

    *position += done;
    return (int)done;
}

static int nevfs_file_write_internal(NevfsVolume* vol, uint32_t ino_num,
                                     NevfsInode* ino, uint64_t* position,
                                     const char* buffer, uint32_t size) {
    uint32_t done = 0;

    while (done < size) {
        uint32_t logical = (uint32_t)((*position + done) / NEVFS_BLOCK_SIZE);
        uint32_t block_off = (uint32_t)((*position + done) % NEVFS_BLOCK_SIZE);
        uint32_t to_copy = NEVFS_BLOCK_SIZE - block_off;
        if (to_copy > size - done) to_copy = size - done;

        uint32_t phys = nevfs_get_block(vol, ino, logical);
        if (!phys) {
            phys = nevfs_alloc_file_block(vol, ino, ino_num, logical);
            if (!phys) break;
        }

        // Read-modify-write if not writing a full block
        if (block_off != 0 || to_copy < NEVFS_BLOCK_SIZE) {
            uint8_t* buf = (uint8_t*)kmalloc(NEVFS_BLOCK_SIZE);
            if (!buf) break;
            if (nevfs_read_block(vol, phys, buf) < 0) { kfree(buf); break; }
            memcpy(buf + block_off, buffer + done, to_copy);
            nevfs_write_block(vol, phys, buf);
            kfree(buf);
        } else {
            // Full block write — no need to read first
            nevfs_write_block(vol, phys, buffer + done);
        }

        done += to_copy;
    }

    // Update file size if grown
    if (*position + done > ino->i_size) {
        ino->i_size = (uint32_t)(*position + done);
    }

    *position += done;
    ino->i_mtime = nevfs_now();
    ino->i_ctime = nevfs_now();
    nevfs_write_inode(vol, ino_num, ino);

    return (int)done;
}

// ============================================================================
// VFS RPC: File object
// ============================================================================

static uint64_t nevfs_file_rpc(NevaObject* obj, const NevaMessage* msg);

static void nevfs_file_destroy(NevaObject* obj) {
    NevfsFile* file = (NevfsFile*)obj;
    kfree(file);
}

static const INevaObjectVTable nevfs_file_vtable = {
    .rpc = nevfs_file_rpc,
    .get_type = NULL,
    .destroy = nevfs_file_destroy,
};

static uint64_t nevfs_file_rpc_unlocked(NevaObject* obj, const NevaMessage* msg) {
    NevfsFile* f = (NevfsFile*)obj;

    if (msg->method == FILE_RPC_READ) {
        // READ(buf, max_size)
        uint32_t max_size = (uint32_t)msg->arg1;
        if (msg->caller) {
            if (max_size > FILE_RPC_IO_MAX) max_size = FILE_RPC_IO_MAX;
            if (!rpc_range_accessible(msg, (uintptr_t)msg->arg0, max_size, 1)) {
                return (uint64_t)-1;
            }
            char* data = (char*)kmalloc(FILE_RPC_IO_MAX);
            if (!data) return (uint64_t)-1;
            int read = nevfs_file_read_internal(f->volume, &f->inode,
                                                &f->position, data, max_size);
            if (read < 0
                || copy_to_rpc(msg, (uintptr_t)msg->arg0, data, (size_t)read) < 0) {
                kfree(data);
                return (uint64_t)-1;
            }
            kfree(data);
            return (uint64_t)read;
        }
        char* buf = (char*)msg->arg0;
        return (uint64_t)nevfs_file_read_internal(f->volume, &f->inode,
                                                   &f->position, buf, max_size);
    }

    if (msg->method == FILE_RPC_WRITE) {
        // WRITE(buf, size)
        if (!f->writable) return (uint64_t)-1;
        if (msg->caller && msg->arg1 > FILE_RPC_IO_MAX) return (uint64_t)-1;
        uint32_t size = (uint32_t)msg->arg1;
        char* data = NULL;
        const char* buf = (const char*)msg->arg0;
        if (msg->caller) {
            data = (char*)kmalloc(FILE_RPC_IO_MAX);
            if (!data) return (uint64_t)-1;
            if (copy_from_rpc(msg, data, (uintptr_t)msg->arg0, size) < 0) {
                kfree(data);
                return (uint64_t)-1;
            }
            buf = data;
        }
        // Check append-only flag
        if (f->inode.i_flags & NEVFS_FL_APPEND) {
            f->position = f->inode.i_size;
        }
        uint64_t result = (uint64_t)nevfs_file_write_internal(f->volume, f->inode_num,
                                                              &f->inode, &f->position,
                                                              buf, size);
        if (data) kfree(data);
        return result;
    }

    if (msg->method == FILE_RPC_CLOSE) {
        return 0;
    }

    if (msg->method == FILE_RPC_SIZE) {
        return (uint64_t)f->inode.i_size;
    }

    if (msg->method == FILE_RPC_SEEK) {
        uint64_t new_pos = msg->arg0;
        if (new_pos > f->inode.i_size) new_pos = f->inode.i_size;
        f->position = new_pos;
        return new_pos;
    }

    if (msg->method == FILE_RPC_STAT) {
        // Pack into uint64: upper 32 = mode, lower 32 = size
        // Caller can also check uid/gid via the inode
        return ((uint64_t)f->inode.i_mode << 32) | (uint64_t)f->inode.i_size;
    }

    if (msg->method == FILE_RPC_CHMOD) {
        uint16_t caller_euid, caller_egid;
        const uint16_t* caller_groups;
        uint8_t caller_ngroups;
        nevfs_getCallerIds(&caller_euid, &caller_egid, &caller_groups, &caller_ngroups);

        // Only owner or root can chmod
        if (caller_euid != 0 && caller_euid != f->inode.i_uid) return (uint64_t)-1;

        f->inode.i_mode = (f->inode.i_mode & NEVFS_S_IFMT) | ((uint16_t)msg->arg0 & ~NEVFS_S_IFMT);
        f->inode.i_ctime = nevfs_now();
        nevfs_write_inode(f->volume, f->inode_num, &f->inode);
        return 0;
    }

    if (msg->method == FILE_RPC_CHOWN) {
        uint16_t caller_euid, caller_egid;
        const uint16_t* caller_groups;
        uint8_t caller_ngroups;
        nevfs_getCallerIds(&caller_euid, &caller_egid, &caller_groups, &caller_ngroups);

        // Only root can chown
        if (caller_euid != 0) return (uint64_t)-1;

        f->inode.i_uid = (uint16_t)msg->arg0;
        f->inode.i_gid = (uint16_t)msg->arg1;
        f->inode.i_ctime = nevfs_now();
        nevfs_write_inode(f->volume, f->inode_num, &f->inode);
        return 0;
    }

    return (uint64_t)-1;
}

static uint64_t nevfs_file_rpc(NevaObject* obj, const NevaMessage* msg) {
    NevfsFile* file = (NevfsFile*)obj;
    int mutating = msg->method == FILE_RPC_WRITE
        || msg->method == FILE_RPC_CHMOD
        || msg->method == FILE_RPC_CHOWN;
    if (!mutating) return nevfs_file_rpc_unlocked(obj, msg);

    NevfsVolume* vol = file->volume;
    uint64_t irq = spinlock_acquire_irqsave(&vol->mutation_lock);
    NevfsInode old_inode = file->inode;
    uint64_t old_position = file->position;
    NevfsSuperblock old_superblock = vol->sb;
    size_t gdt_bytes = (size_t)vol->num_groups * sizeof(NevfsGroupDesc);
    NevfsGroupDesc* old_gdt = (NevfsGroupDesc*)kmalloc(gdt_bytes);
    uint64_t result = (uint64_t)-1;
    if (old_gdt) memcpy(old_gdt, vol->gdt, gdt_bytes);
    if (old_gdt && !vol->failed && fs_journal_begin(vol->journal) == 0) {
        // Refresh cached metadata after serialization so two handles cannot
        // overwrite each other's size, link, or timestamp changes.
        if (nevfs_read_inode(vol, file->inode_num, &file->inode) == 0) {
            result = nevfs_file_rpc_unlocked(obj, msg);
        }
        if (result == (uint64_t)-1) {
            fs_journal_abort(vol->journal);
            file->inode = old_inode;
            file->position = old_position;
            vol->sb = old_superblock;
            memcpy(vol->gdt, old_gdt, gdt_bytes);
        } else if (vol->failed || fs_journal_commit(vol->journal) < 0) {
            if (vol->journal->active) fs_journal_abort(vol->journal);
            file->inode = old_inode;
            file->position = old_position;
            vol->sb = old_superblock;
            memcpy(vol->gdt, old_gdt, gdt_bytes);
            vol->failed = 1;
            result = (uint64_t)-1;
        }
    }
    if (old_gdt) kfree(old_gdt);
    spinlock_release(&vol->mutation_lock);
    spinlock_irq_restore(irq);
    return result;
}

// ============================================================================
// VFS RPC: Volume (filesystem)
// ============================================================================

static uint64_t nevfs_volume_rpc(NevaObject* obj, const NevaMessage* msg);
static uint64_t nevfs_volume_rpc_trusted(NevaObject* obj, const NevaMessage* msg);

static const IVfsVTable nevfs_volume_vtable = {
    .base_vtable = { .rpc = nevfs_volume_rpc, .get_type = NULL, .destroy = NULL },
    .open = NULL,
};

// Create a NevfsFile object for a given inode and register a handle
static uint64_t nevfs_open_file(NevfsVolume* vol, uint32_t ino, NevfsInode* inode,
                                int writable) {
    NevfsFile* f = (NevfsFile*)kmalloc(sizeof(NevfsFile));
    if (!f) return (uint64_t)-1;

    memset(f, 0, sizeof(NevfsFile));
    object_init_typed(&f->interface.base, &nevfs_file_vtable,
                      NEVA_OBJECT_FILE);
    f->dev = vol->dev;
    f->volume = vol;
    f->inode_num = ino;
    f->inode = *inode; // Cache the inode
    f->position = 0;
    f->writable = writable;

    return (uint64_t)handle_register_owned(&f->interface.base);
}

// Context for list callback
typedef struct {
    char*    buf;
    uint32_t buf_size;
    uint32_t written;
} ListCtx;

static int list_cb(const NevfsDirEntry* entry, const char* name, void* ctx) {
    (void)entry;
    ListCtx* lc = (ListCtx*)ctx;

    uint32_t name_len = (uint32_t)strlen(name);
    // Format: "name\n"
    if (lc->written + name_len + 1 >= lc->buf_size) return 0;

    memcpy(lc->buf + lc->written, name, name_len);
    lc->written += name_len;
    lc->buf[lc->written++] = '\n';

    return 0;
}

static uint64_t nevfs_volume_rpc_unlocked(NevaObject* obj, const NevaMessage* msg) {
    NevfsVolume* vol = (NevfsVolume*)obj;

    // OPEN(path)
    if (msg->method == VFS_RPC_OPEN || msg->method == VFS_RPC_OPEN_EXEC) {
        const char* path = (const char*)msg->arg0;
        uint32_t ino;
        NevfsInode inode;

        if (nevfs_resolve_path(vol, path, &ino, &inode, 0) < 0)
            return (uint64_t)-1;

        int executable_open = msg->method == VFS_RPC_OPEN_EXEC;
        if (executable_open
            && (inode.i_mode & NEVFS_S_IFMT) != NEVFS_S_IFREG) {
            return (uint64_t)-1;
        }

        // Executable images must be both readable and executable by the caller.
        uint16_t uid, gid;
        const uint16_t* grps;
        uint8_t ngrps;
        nevfs_getCallerIds(&uid, &gid, &grps, &ngrps);
        int access = NEVFS_ACCESS_READ;
        if (executable_open) access |= NEVFS_ACCESS_EXEC;
        if (nevfs_check_access(&inode, uid, gid, grps, ngrps, access) < 0)
            return (uint64_t)-1;

        // Directories can be opened (for list via file handle)
        // but we also check exec on parent directory (already traversed)
        int writable = 0;
        if ((inode.i_mode & NEVFS_S_IFMT) == NEVFS_S_IFREG) {
            // Check if write access is also available
            if (nevfs_check_access(&inode, uid, gid, grps, ngrps, NEVFS_ACCESS_WRITE) == 0) {
                writable = 1;
            }
            // Check immutable flag
            if (inode.i_flags & NEVFS_FL_IMMUTABLE) writable = 0;
        }

        return nevfs_open_file(vol, ino, &inode, writable);
    }

    // LIST(buf, size, subpath)
    if (msg->method == VFS_RPC_LIST) {
        char* buf = (char*)msg->arg0;
        uint32_t buf_size = (uint32_t)msg->arg1;
        const char* subpath = (const char*)msg->arg2;

        uint32_t dir_ino;
        NevfsInode dir_inode;

        if (!subpath || *subpath == '\0') {
            // List root
            if (nevfs_read_inode(vol, NEVFS_ROOT_INO, &dir_inode) < 0)
                return (uint64_t)-1;
            dir_ino = NEVFS_ROOT_INO;
        } else {
            if (nevfs_resolve_path(vol, subpath, &dir_ino, &dir_inode, 0) < 0)
                return (uint64_t)-1;
        }

        if ((dir_inode.i_mode & NEVFS_S_IFMT) != NEVFS_S_IFDIR)
            return (uint64_t)-1;

        // Check read+exec on directory
        uint16_t uid, gid;
        const uint16_t* grps;
        uint8_t ngrps;
        nevfs_getCallerIds(&uid, &gid, &grps, &ngrps);
        if (nevfs_check_access(&dir_inode, uid, gid, grps, ngrps,
                               NEVFS_ACCESS_READ | NEVFS_ACCESS_EXEC) < 0)
            return (uint64_t)-1;

        ListCtx ctx = { buf, buf_size, 0 };
        nevfs_scan_dir(vol, &dir_inode, list_cb, &ctx);
        return (uint64_t)ctx.written;
    }

    // CREATE(path)
    if (msg->method == VFS_RPC_CREATE) {
        const char* path = (const char*)msg->arg0;

        uint32_t dir_ino;
        NevfsInode dir_inode;
        char name[256];

        if (nevfs_resolve_parent(vol, path, &dir_ino, &dir_inode, name, sizeof(name)) < 0)
            return (uint64_t)-1;

        // Check write permission on parent directory
        uint16_t uid, gid;
        const uint16_t* grps;
        uint8_t ngrps;
        nevfs_getCallerIds(&uid, &gid, &grps, &ngrps);
        if (nevfs_check_access(&dir_inode, uid, gid, grps, ngrps, NEVFS_ACCESS_WRITE) < 0)
            return (uint64_t)-1;

        // Check if already exists
        uint32_t existing_ino;
        NevfsInode existing_inode;
        if (nevfs_dir_lookup(vol, &dir_inode, name, &existing_ino, &existing_inode, NULL) == 0) {
            // Already exists — open it
            return nevfs_open_file(vol, existing_ino, &existing_inode, 1);
        }

        // Allocate a new inode
        uint32_t new_ino = nevfs_alloc_inode(vol);
        if (!new_ino) return (uint64_t)-1;

        NevfsInode new_inode;
        memset(&new_inode, 0, sizeof(NevfsInode));
        uint16_t requested_mode = (uint16_t)msg->arg1 & 0777U;
        if (requested_mode == 0) {
            requested_mode = NEVFS_S_IRUSR | NEVFS_S_IWUSR
                           | NEVFS_S_IRGRP | NEVFS_S_IROTH;
        }
        new_inode.i_mode = NEVFS_S_IFREG | requested_mode;
        new_inode.i_uid = uid;
        new_inode.i_gid = gid;
        new_inode.i_size = 0;
        new_inode.i_atime = nevfs_now();
        new_inode.i_mtime = nevfs_now();
        new_inode.i_ctime = nevfs_now();
        new_inode.i_links_count = 1;
        new_inode.i_blocks = 0;
        new_inode.i_flags = 0;

        if (nevfs_write_inode(vol, new_ino, &new_inode) < 0) {
            nevfs_free_inode_num(vol, new_ino);
            return (uint64_t)-1;
        }

        // Add directory entry
        if (nevfs_dir_add_entry(vol, dir_ino, &dir_inode, name, new_ino, NEVFS_FT_REG) < 0) {
            nevfs_free_inode_num(vol, new_ino);
            return (uint64_t)-1;
        }

        return nevfs_open_file(vol, new_ino, &new_inode, 1);
    }

    // UNLINK(path)
    if (msg->method == VFS_RPC_UNLINK) {
        const char* path = (const char*)msg->arg0;

        uint32_t dir_ino;
        NevfsInode dir_inode;
        char name[256];

        if (nevfs_resolve_parent(vol, path, &dir_ino, &dir_inode, name, sizeof(name)) < 0)
            return (uint64_t)-1;

        // Check write permission on parent directory
        uint16_t uid, gid;
        const uint16_t* grps;
        uint8_t ngrps;
        nevfs_getCallerIds(&uid, &gid, &grps, &ngrps);
        if (nevfs_check_access(&dir_inode, uid, gid, grps, ngrps, NEVFS_ACCESS_WRITE) < 0)
            return (uint64_t)-1;

        // Find the entry
        uint32_t target_ino;
        NevfsInode target_inode;
        if (nevfs_dir_lookup(vol, &dir_inode, name, &target_ino, &target_inode, NULL) < 0)
            return (uint64_t)-1;

        // Check immutable flag
        if (target_inode.i_flags & NEVFS_FL_IMMUTABLE) return (uint64_t)-1;

        // Don't unlink directories (use RMDIR)
        if ((target_inode.i_mode & NEVFS_S_IFMT) == NEVFS_S_IFDIR)
            return (uint64_t)-1;

        // Remove directory entry
        if (nevfs_dir_remove_entry(vol, dir_ino, &dir_inode, name) < 0)
            return (uint64_t)-1;

        // Decrement link count
        target_inode.i_links_count--;

        if (target_inode.i_links_count == 0) {
            // No more links — free blocks and inode
            nevfs_free_inode_blocks(vol, &target_inode);
            nevfs_write_inode(vol, target_ino, &target_inode);
            nevfs_free_inode_num(vol, target_ino);
        } else {
            target_inode.i_ctime = nevfs_now();
            nevfs_write_inode(vol, target_ino, &target_inode);
        }

        return 0;
    }

    // MKDIR(path)
    if (msg->method == VFS_RPC_MKDIR) {
        const char* path = (const char*)msg->arg0;

        uint32_t dir_ino;
        NevfsInode dir_inode;
        char name[256];

        if (nevfs_resolve_parent(vol, path, &dir_ino, &dir_inode, name, sizeof(name)) < 0)
            return (uint64_t)-1;

        uint16_t uid, gid;
        const uint16_t* grps;
        uint8_t ngrps;
        nevfs_getCallerIds(&uid, &gid, &grps, &ngrps);
        if (nevfs_check_access(&dir_inode, uid, gid, grps, ngrps, NEVFS_ACCESS_WRITE) < 0)
            return (uint64_t)-1;

        // Check if already exists
        uint32_t existing_ino;
        NevfsInode existing_inode;
        if (nevfs_dir_lookup(vol, &dir_inode, name, &existing_ino, &existing_inode, NULL) == 0)
            return (uint64_t)-1;

        // Allocate new inode
        uint32_t new_ino = nevfs_alloc_inode(vol);
        if (!new_ino) return (uint64_t)-1;

        // Allocate first data block for the directory
        uint32_t first_block = nevfs_alloc_block(vol);
        if (!first_block) {
            nevfs_free_inode_num(vol, new_ino);
            return (uint64_t)-1;
        }

        // Initialize directory entries: "." and ".."
        uint8_t* dir_buf = (uint8_t*)kmalloc(NEVFS_BLOCK_SIZE);
        if (!dir_buf) {
            nevfs_free_block(vol, first_block);
            nevfs_free_inode_num(vol, new_ino);
            return (uint64_t)-1;
        }
        memset(dir_buf, 0, NEVFS_BLOCK_SIZE);

        // "." entry
        NevfsDirEntry* dot = (NevfsDirEntry*)dir_buf;
        dot->d_inode = new_ino;
        dot->d_rec_len = 12;
        dot->d_name_len = 1;
        dot->d_file_type = NEVFS_FT_DIR;
        dir_buf[sizeof(NevfsDirEntry)] = '.';

        // ".." entry
        NevfsDirEntry* dotdot = (NevfsDirEntry*)(dir_buf + 12);
        dotdot->d_inode = dir_ino;
        dotdot->d_rec_len = (uint16_t)(NEVFS_BLOCK_SIZE - 12);
        dotdot->d_name_len = 2;
        dotdot->d_file_type = NEVFS_FT_DIR;
        dir_buf[12 + sizeof(NevfsDirEntry)] = '.';
        dir_buf[12 + sizeof(NevfsDirEntry) + 1] = '.';

        nevfs_write_block(vol, first_block, dir_buf);
        kfree(dir_buf);

        // Initialize inode
        NevfsInode new_inode;
        memset(&new_inode, 0, sizeof(NevfsInode));
        new_inode.i_mode = NEVFS_S_IFDIR | 0755;
        new_inode.i_uid = uid;
        new_inode.i_gid = gid;
        new_inode.i_size = NEVFS_BLOCK_SIZE;
        new_inode.i_atime = nevfs_now();
        new_inode.i_mtime = nevfs_now();
        new_inode.i_ctime = nevfs_now();
        new_inode.i_links_count = 2; // Self (.) + parent's link (..)
        new_inode.i_blocks = NEVFS_BLOCK_SIZE / 512;
        new_inode.i_block[0] = first_block;

        if (nevfs_write_inode(vol, new_ino, &new_inode) < 0) {
            nevfs_free_block(vol, first_block);
            nevfs_free_inode_num(vol, new_ino);
            return (uint64_t)-1;
        }

        // Add entry in parent directory
        if (nevfs_dir_add_entry(vol, dir_ino, &dir_inode, name, new_ino, NEVFS_FT_DIR) < 0) {
            nevfs_free_block(vol, first_block);
            nevfs_free_inode_num(vol, new_ino);
            return (uint64_t)-1;
        }

        // Increment parent's link count (for the ".." entry)
        dir_inode.i_links_count++;
        dir_inode.i_mtime = nevfs_now();
        dir_inode.i_ctime = nevfs_now();
        nevfs_write_inode(vol, dir_ino, &dir_inode);

        return 0;
    }

    // RMDIR(path)
    if (msg->method == VFS_RPC_RMDIR) {
        const char* path = (const char*)msg->arg0;

        uint32_t dir_ino;
        NevfsInode dir_inode;
        char name[256];

        if (nevfs_resolve_parent(vol, path, &dir_ino, &dir_inode, name, sizeof(name)) < 0)
            return (uint64_t)-1;

        uint16_t uid, gid;
        const uint16_t* grps;
        uint8_t ngrps;
        nevfs_getCallerIds(&uid, &gid, &grps, &ngrps);
        if (nevfs_check_access(&dir_inode, uid, gid, grps, ngrps, NEVFS_ACCESS_WRITE) < 0)
            return (uint64_t)-1;

        uint32_t target_ino;
        NevfsInode target_inode;
        if (nevfs_dir_lookup(vol, &dir_inode, name, &target_ino, &target_inode, NULL) < 0)
            return (uint64_t)-1;

        if ((target_inode.i_mode & NEVFS_S_IFMT) != NEVFS_S_IFDIR)
            return (uint64_t)-1;

        // Check directory is empty (only . and ..)
        // Quick check: if size > block size, definitely not empty
        // Actually, scan for entries other than . and ..
        int is_empty = 1;
        uint32_t dir_size = target_inode.i_size;
        uint32_t offset = 0;
        while (offset < dir_size) {
            uint32_t logical = offset / NEVFS_BLOCK_SIZE;
            uint32_t phys = nevfs_get_block(vol, &target_inode, logical);
            if (!phys) break;

            uint8_t* buf = (uint8_t*)kmalloc(NEVFS_BLOCK_SIZE);
            if (!buf) break;
            if (nevfs_read_block(vol, phys, buf) < 0) { kfree(buf); break; }

            uint32_t scan_off = 0;
            while (scan_off < NEVFS_BLOCK_SIZE && offset + scan_off < dir_size) {
                NevfsDirEntry* entry = (NevfsDirEntry*)(buf + scan_off);
                if (!nevfs_dir_entry_valid(vol, entry,
                                           NEVFS_BLOCK_SIZE - scan_off)) {
                    kfree(buf);
                    return (uint64_t)-1;
                }

                if (entry->d_inode != 0 && entry->d_inode != target_ino
                    && entry->d_inode != dir_ino) {
                    is_empty = 0;
                    kfree(buf);
                    goto done_empty_check;
                }

                scan_off += entry->d_rec_len;
            }
            kfree(buf);
            offset += NEVFS_BLOCK_SIZE;
        }
        done_empty_check:

        if (!is_empty) return (uint64_t)-1;

        // Remove entry from parent
        if (nevfs_dir_remove_entry(vol, dir_ino, &dir_inode, name) < 0)
            return (uint64_t)-1;

        // Free blocks and inode
        nevfs_free_inode_blocks(vol, &target_inode);
        nevfs_write_inode(vol, target_ino, &target_inode);
        nevfs_free_inode_num(vol, target_ino);

        // Decrement parent's link count
        dir_inode.i_links_count--;
        dir_inode.i_mtime = nevfs_now();
        dir_inode.i_ctime = nevfs_now();
        nevfs_write_inode(vol, dir_ino, &dir_inode);

        return 0;
    }

    // RENAME(old_path, new_path). The redo journal commits both directory
    // changes as one unit, so recovery exposes either name but never neither.
    // Directory moves remain unsupported until parent-link updates are covered.
    if (msg->method == VFS_RPC_RENAME) {
        const char* old_path = (const char*)msg->arg0;
        const char* new_path = (const char*)msg->arg1;
        uint32_t old_dir_ino;
        uint32_t new_dir_ino;
        NevfsInode old_dir;
        NevfsInode new_dir;
        char old_name[256];
        char new_name[256];
        if (nevfs_resolve_parent(vol, old_path, &old_dir_ino, &old_dir,
                                 old_name, sizeof(old_name)) < 0
            || nevfs_resolve_parent(vol, new_path, &new_dir_ino, &new_dir,
                                    new_name, sizeof(new_name)) < 0) {
            return (uint64_t)-1;
        }

        uint16_t uid, gid;
        const uint16_t* groups;
        uint8_t group_count;
        nevfs_getCallerIds(&uid, &gid, &groups, &group_count);
        if (nevfs_check_access(&old_dir, uid, gid, groups, group_count,
                               NEVFS_ACCESS_WRITE) < 0
            || nevfs_check_access(&new_dir, uid, gid, groups, group_count,
                                  NEVFS_ACCESS_WRITE) < 0) {
            return (uint64_t)-1;
        }

        uint32_t target_ino;
        NevfsInode target;
        if (nevfs_dir_lookup(vol, &old_dir, old_name,
                             &target_ino, &target, NULL) < 0
            || (target.i_mode & NEVFS_S_IFMT) == NEVFS_S_IFDIR
            || (target.i_flags & NEVFS_FL_IMMUTABLE)) {
            return (uint64_t)-1;
        }
        uint32_t existing_ino;
        NevfsInode existing;
        if (nevfs_dir_lookup(vol, &new_dir, new_name,
                             &existing_ino, &existing, NULL) == 0) {
            return (uint64_t)-1;
        }

        if (nevfs_dir_remove_entry(vol, old_dir_ino, &old_dir, old_name) < 0) {
            return (uint64_t)-1;
        }
        NevfsInode* destination_dir = &new_dir;
        if (old_dir_ino == new_dir_ino) destination_dir = &old_dir;
        uint8_t file_type = (target.i_mode & NEVFS_S_IFMT) == NEVFS_S_IFLNK
            ? NEVFS_FT_LNK : NEVFS_FT_REG;
        if (nevfs_dir_add_entry(vol, new_dir_ino, destination_dir, new_name,
                                target_ino, file_type) < 0) {
            return (uint64_t)-1;
        }
        target.i_ctime = nevfs_now();
        return nevfs_write_inode(vol, target_ino, &target) < 0
            ? (uint64_t)-1 : 0;
    }

    // LINK(existing_path, new_path)
    if (msg->method == VFS_RPC_LINK) {
        const char* existing_path = (const char*)msg->arg0;
        const char* new_path = (const char*)msg->arg1;

        // Resolve existing file
        uint32_t existing_ino;
        NevfsInode existing_inode;
        if (nevfs_resolve_path(vol, existing_path, &existing_ino, &existing_inode, 0) < 0)
            return (uint64_t)-1;

        // Can't hardlink directories
        if ((existing_inode.i_mode & NEVFS_S_IFMT) == NEVFS_S_IFDIR)
            return (uint64_t)-1;

        // Resolve parent of new path
        uint32_t dir_ino;
        NevfsInode dir_inode;
        char name[256];
        if (nevfs_resolve_parent(vol, new_path, &dir_ino, &dir_inode, name, sizeof(name)) < 0)
            return (uint64_t)-1;

        uint16_t uid, gid;
        const uint16_t* grps;
        uint8_t ngrps;
        nevfs_getCallerIds(&uid, &gid, &grps, &ngrps);
        if (nevfs_check_access(&dir_inode, uid, gid, grps, ngrps, NEVFS_ACCESS_WRITE) < 0)
            return (uint64_t)-1;

        // Check immutable flag on existing file
        if (existing_inode.i_flags & NEVFS_FL_IMMUTABLE) return (uint64_t)-1;

        // Add directory entry
        if (nevfs_dir_add_entry(vol, dir_ino, &dir_inode, name, existing_ino,
                                NEVFS_FT_REG) < 0)
            return (uint64_t)-1;

        // Increment link count
        existing_inode.i_links_count++;
        existing_inode.i_ctime = nevfs_now();
        nevfs_write_inode(vol, existing_ino, &existing_inode);

        return 0;
    }

    return (uint64_t)-1;
}

static uint64_t nevfs_volume_rpc_trusted(NevaObject* obj, const NevaMessage* msg) {
    NevfsVolume* vol = (NevfsVolume*)obj;
    int mutating = msg->method == VFS_RPC_CREATE
        || msg->method == VFS_RPC_UNLINK
        || msg->method == VFS_RPC_MKDIR
        || msg->method == VFS_RPC_RMDIR
        || msg->method == VFS_RPC_RENAME
        || msg->method == VFS_RPC_LINK;
    if (!mutating) return nevfs_volume_rpc_unlocked(obj, msg);

    uint64_t irq = spinlock_acquire_irqsave(&vol->mutation_lock);
    NevfsSuperblock old_superblock = vol->sb;
    size_t gdt_bytes = (size_t)vol->num_groups * sizeof(NevfsGroupDesc);
    NevfsGroupDesc* old_gdt = (NevfsGroupDesc*)kmalloc(gdt_bytes);
    uint64_t result = (uint64_t)-1;
    if (old_gdt) memcpy(old_gdt, vol->gdt, gdt_bytes);
    if (old_gdt && !vol->failed && fs_journal_begin(vol->journal) == 0) {
        result = nevfs_volume_rpc_unlocked(obj, msg);
        if (result == (uint64_t)-1
            || (msg->method == VFS_RPC_CREATE && result == 0)) {
            fs_journal_abort(vol->journal);
            vol->sb = old_superblock;
            memcpy(vol->gdt, old_gdt, gdt_bytes);
            result = (uint64_t)-1;
        } else if (vol->failed || fs_journal_commit(vol->journal) < 0) {
            if (vol->journal->active) fs_journal_abort(vol->journal);
            if (msg->method == VFS_RPC_CREATE && result != 0) {
                handle_release((neva_handle_t)result);
            }
            vol->sb = old_superblock;
            memcpy(vol->gdt, old_gdt, gdt_bytes);
            vol->failed = 1;
            result = (uint64_t)-1;
        }
    }
    if (old_gdt) kfree(old_gdt);
    spinlock_release(&vol->mutation_lock);
    spinlock_irq_restore(irq);
    return result;
}

static uint64_t nevfs_volume_rpc(NevaObject* obj, const NevaMessage* msg) {
    return vfs_dispatch_with_user_copy(obj, msg, nevfs_volume_rpc_trusted);
}

// ============================================================================
// Mount
// ============================================================================

static int nevfs_validate_volume(NevfsVolume* vol) {
    uint64_t free_blocks = 0;
    uint64_t free_inodes = 0;
    uint32_t inode_table_blocks =
        (vol->inodes_per_group * vol->inode_size + NEVFS_BLOCK_SIZE - 1)
        / NEVFS_BLOCK_SIZE;
    uint8_t* block_bitmap = (uint8_t*)kmalloc(NEVFS_BLOCK_SIZE);
    uint8_t* inode_bitmap = (uint8_t*)kmalloc(NEVFS_BLOCK_SIZE);
    if (!block_bitmap || !inode_bitmap) {
        if (block_bitmap) kfree(block_bitmap);
        if (inode_bitmap) kfree(inode_bitmap);
        return -1;
    }

    for (uint32_t group = 0; group < vol->num_groups; group++) {
        uint64_t group_start = (uint64_t)vol->first_data_block
                             + (uint64_t)group * vol->blocks_per_group;
        uint64_t group_end = group_start + vol->blocks_per_group;
        if (group_start >= vol->blocks_count) goto invalid;
        if (group_end > vol->blocks_count) group_end = vol->blocks_count;
        const NevfsGroupDesc* desc = &vol->gdt[group];
        if (desc->bg_block_bitmap < group_start
            || desc->bg_block_bitmap >= group_end
            || desc->bg_inode_bitmap < group_start
            || desc->bg_inode_bitmap >= group_end
            || desc->bg_inode_table < group_start
            || (uint64_t)desc->bg_inode_table + inode_table_blocks > group_end
            || desc->bg_block_bitmap == desc->bg_inode_bitmap) {
            goto invalid;
        }
        if (nevfs_read_block(vol, desc->bg_block_bitmap, block_bitmap) < 0
            || nevfs_read_block(vol, desc->bg_inode_bitmap, inode_bitmap) < 0) {
            goto invalid;
        }

        uint32_t group_blocks = (uint32_t)(group_end - group_start);
        uint32_t group_free_blocks = 0;
        for (uint32_t bit = 0; bit < group_blocks; bit++) {
            if (!(block_bitmap[bit / 8] & (1U << (bit % 8)))) {
                group_free_blocks++;
            }
        }
        if (group_free_blocks != desc->bg_free_blocks) goto invalid;
        free_blocks += group_free_blocks;

        uint32_t first_inode = group * vol->inodes_per_group + 1;
        uint32_t group_inodes = vol->inodes_per_group;
        if ((uint64_t)first_inode + group_inodes - 1 > vol->inodes_count) {
            group_inodes = vol->inodes_count - first_inode + 1;
        }
        uint32_t group_free_inodes = 0;
        for (uint32_t bit = 0; bit < group_inodes; bit++) {
            if (!(inode_bitmap[bit / 8] & (1U << (bit % 8)))) {
                group_free_inodes++;
                continue;
            }
            uint32_t inode_number = first_inode + bit;
            if (inode_number == 1) continue;
            NevfsInode inode;
            if (nevfs_read_inode(vol, inode_number, &inode) < 0
                || inode.i_links_count == 0) {
                goto invalid;
            }
            uint16_t type = inode.i_mode & NEVFS_S_IFMT;
            if (type != NEVFS_S_IFREG && type != NEVFS_S_IFDIR
                && type != NEVFS_S_IFLNK) {
                goto invalid;
            }
            for (uint32_t pointer = 0; pointer < NEVFS_N_BLOCKS; pointer++) {
                uint32_t block = inode.i_block[pointer];
                if (block != 0
                    && (block < vol->first_data_block
                        || block >= vol->blocks_count)) {
                    goto invalid;
                }
            }
        }
        if (group_free_inodes != desc->bg_free_inodes) goto invalid;
        free_inodes += group_free_inodes;
    }

    if (free_blocks != vol->sb.s_free_blocks
        || free_inodes != vol->sb.s_free_inodes) {
        goto invalid;
    }
    NevfsInode root;
    if (nevfs_read_inode(vol, NEVFS_ROOT_INO, &root) < 0
        || (root.i_mode & NEVFS_S_IFMT) != NEVFS_S_IFDIR
        || root.i_links_count < 2) {
        goto invalid;
    }
    kfree(inode_bitmap);
    kfree(block_bitmap);
    return 0;

invalid:
    kfree(inode_bitmap);
    kfree(block_bitmap);
    return -1;
}

IVfs* nevfs_mount(IBlockDevice* dev) {
    if (!dev) return NULL;

    const IBlockDeviceVTable* block_vtable = blk_vt(dev);
    uint64_t device_sectors = block_vtable->get_size(dev);
    if (device_sectors < NEVFS_BLOCK_SIZE / BLOCK_SIZE || !block_vtable->flush) {
        return NULL;
    }

    // Read superblock from block 1
    uint8_t sb_buf[NEVFS_BLOCK_SIZE];
    uint32_t sectors_per_block = NEVFS_BLOCK_SIZE / BLOCK_SIZE;

    // Temporary volume just for block I/O
    NevfsVolume temp_vol;
    memset(&temp_vol, 0, sizeof(NevfsVolume));
    temp_vol.dev = dev;
    temp_vol.sectors_per_block = sectors_per_block;
    temp_vol.block_size = NEVFS_BLOCK_SIZE;

    if (nevfs_read_block(&temp_vol, 1, sb_buf) < 0) return NULL;

    NevfsSuperblock* sb = (NevfsSuperblock*)sb_buf;
    if (sb->s_magic != NEVFS_MAGIC) return NULL;
    if (sb->s_version != NEVFS_VERSION) return NULL;

    uint32_t block_size = sb->s_block_size;
    uint32_t blocks_count = sb->s_blocks_count;
    uint32_t blocks_per_group = sb->s_blocks_per_group;
    uint32_t inodes_per_group = sb->s_inodes_per_group;
    uint32_t inode_size = sb->s_inode_size;
    uint32_t first_data_block = sb->s_first_data_block;
    if (block_size != NEVFS_BLOCK_SIZE
        || blocks_count == 0
        || (uint64_t)blocks_count * (NEVFS_BLOCK_SIZE / BLOCK_SIZE) > device_sectors
        || blocks_per_group == 0 || blocks_per_group > NEVFS_BLOCK_SIZE * 8U
        || inodes_per_group == 0 || inodes_per_group > NEVFS_BLOCK_SIZE * 8U
        || inode_size != sizeof(NevfsInode)
        || sb->s_inodes_count == 0
        || sb->s_free_blocks > blocks_count
        || sb->s_free_inodes > sb->s_inodes_count) {
        return NULL;
    }
    uint32_t usable_blocks = blocks_count > first_data_block
        ? blocks_count - first_data_block : 0;
    if (usable_blocks == 0) return NULL;
    uint32_t num_groups = (usable_blocks + blocks_per_group - 1)
                        / blocks_per_group;
    if (num_groups == 0
        || sb->s_inodes_count != num_groups * inodes_per_group) {
        return NULL;
    }
    uint32_t gdt_blocks = (num_groups * sizeof(NevfsGroupDesc)
                           + NEVFS_BLOCK_SIZE - 1) / NEVFS_BLOCK_SIZE;
    uint32_t journal_start_block = 2 + gdt_blocks;
    if (first_data_block != journal_start_block + NEVFS_JOURNAL_BLOCKS) {
        return NULL;
    }

    // Allocate volume struct
    NevfsVolume* vol = (NevfsVolume*)kmalloc(sizeof(NevfsVolume));
    if (!vol) return NULL;
    memset(vol, 0, sizeof(NevfsVolume));

    object_init_typed(&vol->interface.base,
                      (const INevaObjectVTable*)&nevfs_volume_vtable,
                      NEVA_OBJECT_VFS);
    vol->dev = dev;
    vol->block_size = block_size;
    vol->sectors_per_block = vol->block_size / BLOCK_SIZE;
    vol->inodes_per_group = inodes_per_group;
    vol->blocks_per_group = blocks_per_group;
    vol->inode_size = (uint16_t)inode_size;
    vol->first_data_block = first_data_block;
    vol->blocks_count = blocks_count;
    vol->inodes_count = sb->s_inodes_count;
    vol->num_groups = num_groups;

    memcpy(&vol->sb, sb, sizeof(NevfsSuperblock));
    spinlock_init(&vol->lock);
    spinlock_init(&vol->mutation_lock);

    vol->journal = (FsJournal*)kmalloc(sizeof(FsJournal));
    if (!vol->journal
        || fs_journal_init(vol->journal, dev,
                           (uint64_t)journal_start_block * sectors_per_block,
                           NEVFS_JOURNAL_BLOCKS * sectors_per_block) < 0
        || fs_journal_recover(vol->journal) < 0) {
        if (vol->journal) kfree(vol->journal);
        kfree(vol);
        return NULL;
    }

    // Cache the GDT (group descriptor table)
    vol->gdt = (NevfsGroupDesc*)kmalloc(gdt_blocks * NEVFS_BLOCK_SIZE);
    if (!vol->gdt) {
        kfree(vol->journal);
        kfree(vol);
        return NULL;
    }

    for (uint32_t i = 0; i < gdt_blocks; i++) {
        if (nevfs_read_block(vol, 2 + i, (uint8_t*)vol->gdt + i * NEVFS_BLOCK_SIZE) < 0) {
            kfree(vol->gdt);
            kfree(vol->journal);
            kfree(vol);
            return NULL;
        }
    }

    if (nevfs_validate_volume(vol) < 0) {
        kfree(vol->gdt);
        kfree(vol->journal);
        kfree(vol);
        return NULL;
    }

    LOG_INFO0("nevfs: mounted successfully\n");
    LOG_INFO_U("nevfs: blocks=", vol->blocks_count);
    LOG_INFO_U("nevfs: inodes=", vol->inodes_count);
    LOG_INFO_U("nevfs: groups=", vol->num_groups);

    return &vol->interface;
}
