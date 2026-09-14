#include "../apps/fsd_tree.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static unsigned char disk[700 * 512];
static unsigned char baseline[sizeof(disk)];
static FsdTree tree;
static int step, fail_at;
static int io(void* context, int write, uint64_t sector, uint32_t count, void* data) {
    (void)context;
    assert(sector >= 64 && sector + count <= FSD_TREE_END_SECTOR);
    if (++step == fail_at) return -1;
    if (write) memcpy(disk + sector*512, data, count*512);
    else memcpy(data, disk + sector*512, count*512);
    return 0;
}
static int flush(void* context) { (void)context; return ++step == fail_at ? -1 : 0; }
static int directory(void* context, uint32_t node) { (void)context; return node == 5; }
static void init(void) {
    memset(&tree, 0, sizeof(tree));
    tree.io = (FsdTreeIo){.transfer=io, .flush=flush, .directory=directory};
    step=0; fail_at=0;
}
static void stage(void) {
    tree.next = tree.current;
    tree.next.nodes[0] = (FsdTreeNode){.generation=1, .parent=5, .kind=2, .mode=0755, .name="dir"};
    tree.next.nodes[1] = (FsdTreeNode){.generation=1, .parent=208, .kind=1, .mode=0644, .name="file", .length=5};
    memcpy(tree.next.data[0], "hello", 5);
}
int main(void) {
    init(); assert(!fsd_tree_load(&tree)); stage(); assert(!fsd_tree_commit(&tree));
    assert(tree.current.generation == 1); memcpy(baseline, disk, sizeof(disk));
    init(); assert(!fsd_tree_load(&tree)); assert(!memcmp(tree.current.data[0], "hello", 5));
    tree.next = tree.current; tree.next.nodes[0].parent=209; assert(fsd_tree_validate(&tree, &tree.next));
    tree.next = tree.current; tree.next.nodes[1].data_slot=8; assert(fsd_tree_validate(&tree, &tree.next));
    tree.next = tree.current; tree.next.nodes[1].length=8193; assert(fsd_tree_validate(&tree, &tree.next));
    tree.next = tree.current; tree.next.nodes[0].parent=6; assert(fsd_tree_validate(&tree, &tree.next));
    tree.next = tree.current; tree.next.nodes[2]=tree.next.nodes[1]; assert(fsd_tree_validate(&tree, &tree.next));
    tree.next = tree.current; strcpy(tree.next.nodes[1].name, ".."); assert(fsd_tree_validate(&tree, &tree.next));
    // Fail every write/flush boundary. Restart must expose exactly the old or
    // committed new snapshot; an uncertain writer cannot make another change.
    for (int fault = 1; fault <= 8; fault++) {
        memcpy(disk, baseline, sizeof(disk)); init(); assert(!fsd_tree_load(&tree));
        tree.next=tree.current; memcpy(tree.next.data[0], "world", 5);
        step=0; fail_at=fault; assert(fsd_tree_commit(&tree)); assert(tree.failed);
        assert(fsd_tree_commit(&tree));
        init(); assert(!fsd_tree_load(&tree));
        assert(!memcmp(tree.current.data[0], fault <= 3 ? "hello" : "world", 5));
    }
    memcpy(disk, baseline, sizeof(disk)); disk[FSD_TREE_HOME_SECTOR * 512 + 700] ^= 1;
    init(); assert(fsd_tree_load(&tree));
    memcpy(disk, baseline, sizeof(disk)); disk[FSD_TREE_HEADER_SECTOR * 512] = 42;
    init(); assert(fsd_tree_load(&tree));
    puts("fsd tree: validation, 8 transaction failure boundaries, replay and corruption PASS");
}
