#pragma once

#include "block.h"
#include <stddef.h>
#include <stdint.h>

#define FS_JOURNAL_MAGIC       0x4E4A524EU
#define FS_JOURNAL_VERSION     1U
#define FS_JOURNAL_MAX_ENTRIES 24U

typedef struct FsJournalEntry FsJournalEntry;

typedef struct FsJournal {
    IBlockDevice* dev;
    uint64_t      start_sector;
    uint32_t      sector_count;
    uint32_t      generation;
    FsJournalEntry* entries;
    uint32_t      entry_count;
    uint32_t      payload_sectors;
    int           active;
} FsJournal;

int fs_journal_init(FsJournal* journal, IBlockDevice* dev,
                    uint64_t start_sector, uint32_t sector_count);
int fs_journal_recover(FsJournal* journal);
int fs_journal_begin(FsJournal* journal);
int fs_journal_read(FsJournal* journal, uint64_t sector, void* buffer,
                    uint32_t count);
int fs_journal_write(FsJournal* journal, uint64_t sector, const void* buffer,
                     uint32_t count);
int fs_journal_commit(FsJournal* journal);
void fs_journal_abort(FsJournal* journal);
