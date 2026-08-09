#include "fs_journal.h"

extern void* kmalloc(size_t size);
extern void kfree(void* ptr);
extern void* memcpy(void* dest, const void* src, size_t n);
extern void* memset(void* dest, int value, size_t n);

#define FS_JOURNAL_COMMITTED 0x434F4D4DU

typedef struct {
    uint64_t target_sector;
    uint32_t sector_count;
    uint32_t data_crc;
} FsJournalDiskEntry;

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t state;
    uint32_t generation;
    uint32_t entry_count;
    uint32_t payload_sectors;
    uint32_t header_crc;
    uint32_t reserved;
    FsJournalDiskEntry entries[FS_JOURNAL_MAX_ENTRIES];
    uint8_t padding[BLOCK_SIZE - 32
                    - FS_JOURNAL_MAX_ENTRIES * sizeof(FsJournalDiskEntry)];
} FsJournalHeader;

struct FsJournalEntry {
    FsJournalEntry* next;
    uint64_t sector;
    uint32_t count;
    uint8_t data[];
};

_Static_assert(sizeof(FsJournalHeader) == BLOCK_SIZE,
               "journal header must occupy one sector");

static const IBlockDeviceVTable* journal_block_vtable(IBlockDevice* dev) {
    return (const IBlockDeviceVTable*)dev->base.vtable;
}

static uint32_t journal_crc32(const void* data, size_t size) {
    const uint8_t* bytes = (const uint8_t*)data;
    uint32_t crc = 0xFFFFFFFFU;
    for (size_t i = 0; i < size; i++) {
        crc ^= bytes[i];
        for (int bit = 0; bit < 8; bit++) {
            uint32_t mask = 0U - (crc & 1U);
            crc = (crc >> 1) ^ (0xEDB88320U & mask);
        }
    }
    return ~crc;
}

static int journal_flush(FsJournal* journal) {
    const IBlockDeviceVTable* vtable = journal_block_vtable(journal->dev);
    return vtable->flush ? vtable->flush(journal->dev) : -1;
}

static void journal_free_entries(FsJournal* journal) {
    FsJournalEntry* entry = journal->entries;
    while (entry) {
        FsJournalEntry* next = entry->next;
        kfree(entry);
        entry = next;
    }
    journal->entries = NULL;
    journal->entry_count = 0;
    journal->payload_sectors = 0;
    journal->active = 0;
}

static int journal_clear(FsJournal* journal) {
    uint8_t zero[BLOCK_SIZE];
    memset(zero, 0, sizeof(zero));
    if (journal_block_vtable(journal->dev)->write(
            journal->dev, (uint32_t)journal->start_sector, zero, 1) != 1) {
        return -1;
    }
    return journal_flush(journal);
}

int fs_journal_init(FsJournal* journal, IBlockDevice* dev,
                    uint64_t start_sector, uint32_t sector_count) {
    if (!journal || !dev || sector_count < 2
        || start_sector > UINT32_MAX
        || start_sector + sector_count > journal_block_vtable(dev)->get_size(dev)) {
        return -1;
    }
    memset(journal, 0, sizeof(*journal));
    journal->dev = dev;
    journal->start_sector = start_sector;
    journal->sector_count = sector_count;
    return 0;
}

int fs_journal_recover(FsJournal* journal) {
    if (!journal || journal->active) return -1;

    FsJournalHeader header;
    const IBlockDeviceVTable* vtable = journal_block_vtable(journal->dev);
    if (vtable->read(journal->dev, (uint32_t)journal->start_sector,
                     &header, 1) != 1) {
        return -1;
    }
    if (header.magic == 0 && header.state == 0) return 0;
    if (header.magic != FS_JOURNAL_MAGIC
        || header.version != FS_JOURNAL_VERSION
        || header.state != FS_JOURNAL_COMMITTED
        || header.entry_count > FS_JOURNAL_MAX_ENTRIES
        || header.payload_sectors >= journal->sector_count) {
        return journal_clear(journal);
    }

    uint32_t stored_crc = header.header_crc;
    header.header_crc = 0;
    if (journal_crc32(&header, sizeof(header)) != stored_crc) {
        return journal_clear(journal);
    }

    uint32_t payload_offset = 0;
    for (uint32_t i = 0; i < header.entry_count; i++) {
        const FsJournalDiskEntry* disk_entry = &header.entries[i];
        uint64_t end = disk_entry->target_sector + disk_entry->sector_count;
        if (disk_entry->sector_count == 0
            || end > vtable->get_size(journal->dev)
            || payload_offset + disk_entry->sector_count > header.payload_sectors) {
            return journal_clear(journal);
        }
        size_t bytes = (size_t)disk_entry->sector_count * BLOCK_SIZE;
        uint8_t* data = (uint8_t*)kmalloc(bytes);
        if (!data) return -1;
        int read = vtable->read(journal->dev,
                                (uint32_t)journal->start_sector + 1 + payload_offset,
                                data, disk_entry->sector_count);
        if (read != (int)disk_entry->sector_count
            || journal_crc32(data, bytes) != disk_entry->data_crc) {
            kfree(data);
            return journal_clear(journal);
        }
        int written = vtable->write(journal->dev,
                                    (uint32_t)disk_entry->target_sector,
                                    data, disk_entry->sector_count);
        kfree(data);
        if (written != (int)disk_entry->sector_count) return -1;
        payload_offset += disk_entry->sector_count;
    }
    if (journal_flush(journal) < 0) return -1;
    journal->generation = header.generation;
    return journal_clear(journal);
}

int fs_journal_begin(FsJournal* journal) {
    if (!journal || journal->active) return -1;
    journal->active = 1;
    return 0;
}

int fs_journal_read(FsJournal* journal, uint64_t sector, void* buffer,
                    uint32_t count) {
    if (!journal || !buffer || count == 0 || sector > UINT32_MAX) return -1;
    for (FsJournalEntry* entry = journal->entries; entry; entry = entry->next) {
        if (entry->sector == sector && entry->count == count) {
            memcpy(buffer, entry->data, (size_t)count * BLOCK_SIZE);
            return (int)count;
        }
    }
    return journal_block_vtable(journal->dev)->read(
        journal->dev, (uint32_t)sector, buffer, count);
}

int fs_journal_write(FsJournal* journal, uint64_t sector, const void* buffer,
                     uint32_t count) {
    if (!journal || !journal->active || !buffer || count == 0
        || sector > UINT32_MAX || journal->entry_count >= FS_JOURNAL_MAX_ENTRIES
        || journal->payload_sectors + count >= journal->sector_count) {
        return -1;
    }
    for (FsJournalEntry* entry = journal->entries; entry; entry = entry->next) {
        if (entry->sector == sector && entry->count == count) {
            memcpy(entry->data, buffer, (size_t)count * BLOCK_SIZE);
            return (int)count;
        }
    }

    size_t bytes = (size_t)count * BLOCK_SIZE;
    if (bytes / BLOCK_SIZE != count
        || bytes > SIZE_MAX - sizeof(FsJournalEntry)) return -1;
    FsJournalEntry* entry = (FsJournalEntry*)kmalloc(sizeof(*entry) + bytes);
    if (!entry) return -1;
    entry->sector = sector;
    entry->count = count;
    memcpy(entry->data, buffer, bytes);
    entry->next = journal->entries;
    journal->entries = entry;
    journal->entry_count++;
    journal->payload_sectors += count;
    return (int)count;
}

int fs_journal_commit(FsJournal* journal) {
    if (!journal || !journal->active) return -1;
    if (!journal->entries) {
        journal_free_entries(journal);
        return 0;
    }

    FsJournalHeader header;
    memset(&header, 0, sizeof(header));
    header.magic = FS_JOURNAL_MAGIC;
    header.version = FS_JOURNAL_VERSION;
    header.state = FS_JOURNAL_COMMITTED;
    header.generation = ++journal->generation;
    header.entry_count = journal->entry_count;
    header.payload_sectors = journal->payload_sectors;

    const IBlockDeviceVTable* vtable = journal_block_vtable(journal->dev);
    uint32_t payload_offset = 0;
    uint32_t index = 0;
    for (FsJournalEntry* entry = journal->entries; entry; entry = entry->next) {
        size_t bytes = (size_t)entry->count * BLOCK_SIZE;
        header.entries[index].target_sector = entry->sector;
        header.entries[index].sector_count = entry->count;
        header.entries[index].data_crc = journal_crc32(entry->data, bytes);
        if (vtable->write(journal->dev,
                          (uint32_t)journal->start_sector + 1 + payload_offset,
                          entry->data, entry->count) != (int)entry->count) {
            fs_journal_abort(journal);
            return -1;
        }
        payload_offset += entry->count;
        index++;
    }
    if (journal_flush(journal) < 0) {
        fs_journal_abort(journal);
        return -1;
    }

    header.header_crc = journal_crc32(&header, sizeof(header));
    if (vtable->write(journal->dev, (uint32_t)journal->start_sector,
                      &header, 1) != 1
        || journal_flush(journal) < 0) {
        fs_journal_abort(journal);
        return -1;
    }

    for (FsJournalEntry* entry = journal->entries; entry; entry = entry->next) {
        if (vtable->write(journal->dev, (uint32_t)entry->sector,
                          entry->data, entry->count) != (int)entry->count) {
            journal_free_entries(journal);
            return -1;
        }
    }
    if (journal_flush(journal) < 0 || journal_clear(journal) < 0) {
        journal_free_entries(journal);
        return -1;
    }
    journal_free_entries(journal);
    return 0;
}

void fs_journal_abort(FsJournal* journal) {
    if (journal) journal_free_entries(journal);
}
