#include "fs_journal.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TEST_SECTORS 160U
#define JOURNAL_START 8U
#define JOURNAL_SECTORS 32U

typedef struct {
    IBlockDevice interface;
    uint8_t media[TEST_SECTORS * BLOCK_SIZE];
    int operation;
    int fail_at;
} FakeBlock;

void* kmalloc(size_t size) {
    return calloc(1, size);
}

void kfree(void* pointer) {
    free(pointer);
}

static int should_fail(FakeBlock* block) {
    block->operation++;
    return block->fail_at > 0 && block->operation == block->fail_at;
}

static int fake_read(IBlockDevice* self, uint32_t sector,
                     void* buffer, uint32_t count) {
    FakeBlock* block = (FakeBlock*)self;
    if ((uint64_t)sector + count > TEST_SECTORS) return -1;
    memcpy(buffer, block->media + (size_t)sector * BLOCK_SIZE,
           (size_t)count * BLOCK_SIZE);
    return (int)count;
}

static int fake_write(IBlockDevice* self, uint32_t sector,
                      const void* buffer, uint32_t count) {
    FakeBlock* block = (FakeBlock*)self;
    if (should_fail(block) || (uint64_t)sector + count > TEST_SECTORS) return -1;
    memcpy(block->media + (size_t)sector * BLOCK_SIZE, buffer,
           (size_t)count * BLOCK_SIZE);
    return (int)count;
}

static uint64_t fake_size(IBlockDevice* self) {
    (void)self;
    return TEST_SECTORS;
}

static int fake_flush(IBlockDevice* self) {
    return should_fail((FakeBlock*)self) ? -1 : 0;
}

static const IBlockDeviceVTable fake_vtable = {
    .base_vtable = { .rpc = NULL, .get_type = NULL, .destroy = NULL },
    .read = fake_read,
    .write = fake_write,
    .get_size = fake_size,
    .flush = fake_flush,
};

static void fake_init(FakeBlock* block) {
    memset(block, 0, sizeof(*block));
    block->interface.base.vtable =
        (const INevaObjectVTable*)&fake_vtable;
}

static int sector_is(const FakeBlock* block, uint32_t sector, uint8_t value) {
    for (size_t i = 0; i < BLOCK_SIZE; i++) {
        if (block->media[(size_t)sector * BLOCK_SIZE + i] != value) return 0;
    }
    return 1;
}

static int run_cut_point(int fail_at) {
    FakeBlock block;
    fake_init(&block);
    memset(block.media + 80U * BLOCK_SIZE, 0x11, BLOCK_SIZE);
    memset(block.media + 90U * BLOCK_SIZE, 0x22, BLOCK_SIZE);

    uint8_t first[BLOCK_SIZE];
    uint8_t second[BLOCK_SIZE];
    memset(first, 0xA1, sizeof(first));
    memset(second, 0xB2, sizeof(second));

    FsJournal journal;
    if (fs_journal_init(&journal, &block.interface,
                        JOURNAL_START, JOURNAL_SECTORS) < 0
        || fs_journal_begin(&journal) < 0
        || fs_journal_write(&journal, 80, first, 1) != 1
        || fs_journal_write(&journal, 90, second, 1) != 1) {
        return -1;
    }
    block.fail_at = fail_at;
    (void)fs_journal_commit(&journal);

    // Simulate a reboot: volatile transaction state is lost, persistent media
    // remains, and mount recovery runs without the injected I/O failure.
    block.fail_at = 0;
    block.operation = 0;
    FsJournal recovered;
    if (fs_journal_init(&recovered, &block.interface,
                        JOURNAL_START, JOURNAL_SECTORS) < 0
        || fs_journal_recover(&recovered) < 0) {
        return -1;
    }

    int old_state = sector_is(&block, 80, 0x11)
                 && sector_is(&block, 90, 0x22);
    int new_state = sector_is(&block, 80, 0xA1)
                 && sector_is(&block, 90, 0xB2);
    return old_state || new_state ? 0 : -1;
}

int main(void) {
    for (int fail_at = 1; fail_at <= 14; fail_at++) {
        if (run_cut_point(fail_at) < 0) {
            fprintf(stderr, "fs_journal_test: torn transaction at cut %d\n",
                    fail_at);
            return 1;
        }
    }

    FakeBlock block;
    fake_init(&block);
    memset(block.media + JOURNAL_START * BLOCK_SIZE, 0xCC, BLOCK_SIZE);
    FsJournal journal;
    if (fs_journal_init(&journal, &block.interface,
                        JOURNAL_START, JOURNAL_SECTORS) < 0
        || fs_journal_recover(&journal) < 0
        || !sector_is(&block, JOURNAL_START, 0)) {
        fprintf(stderr, "fs_journal_test: corrupt header did not fail closed\n");
        return 1;
    }

    puts("fs_journal_test: PASS");
    return 0;
}
