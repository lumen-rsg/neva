#include "fsd_tree.h"
#include <string.h>

#define TREE_FILE 1U
#define TREE_DIRECTORY 2U

typedef struct {
    uint32_t magic;
    uint32_t generation;
    uint32_t payload_checksum;
    uint32_t checksum;
    uint8_t reserved[496];
} TreeCommit;
_Static_assert(sizeof(FsdTreeNode) == 64, "tree node disk layout");
_Static_assert(sizeof(FsdTreeImage) % 512U == 0, "tree sector layout");
_Static_assert(FSD_TREE_END_SECTOR <= 83U * 8U, "tree must fit reserved journal");

static uint32_t crc32(const void* data, size_t length) {
    const uint8_t* bytes = data;
    uint32_t crc = UINT32_MAX;
    for (size_t i = 0; i < length; i++) {
        crc ^= bytes[i];
        for (unsigned bit = 0; bit < 8; bit++) crc = (crc >> 1) ^ (0xedb88320U & (0U - (crc & 1U)));
    }
    return ~crc;
}

static int zero(const void* data, size_t length) {
    const uint8_t* bytes = data;
    for (size_t i = 0; i < length; i++) if (bytes[i]) return 0;
    return 1;
}

uint32_t fsd_tree_checksum(FsdTreeImage* image) {
    uint32_t saved = image->checksum;
    image->checksum = 0;
    uint32_t value = crc32(image, sizeof(*image));
    image->checksum = saved;
    return value;
}

int fsd_tree_validate(const FsdTree* tree, const FsdTreeImage* image) {
    uint32_t slots = 0;
    if (!zero(image->reserved, sizeof(image->reserved))) return -1;
    for (uint32_t i = 0; i < FSD_TREE_NODES; i++) {
        const FsdTreeNode* node = &image->nodes[i];
        if (!zero(node->reserved, sizeof(node->reserved)) || node->name[31]) return -1;
        if (!node->kind) continue;
        if (!node->generation || (node->kind != TREE_FILE && node->kind != TREE_DIRECTORY)
            || (node->mode & ~0777U) || !node->name[0] || node->name[31]) return -1;
        for (uint32_t c = 0; c < 31 && node->name[c]; c++) {
            if ((uint8_t)node->name[c] < 32 || (uint8_t)node->name[c] > 126
                || node->name[c] == '/' || node->name[c] == '\\') return -1;
        }
        if (!strcmp(node->name, ".") || !strcmp(node->name, "..")) return -1;
        if (node->kind == TREE_FILE) {
            if (node->length > FSD_TREE_FILE_BYTES || node->data_slot >= FSD_TREE_FILES
                || (slots & (1U << node->data_slot))) return -1;
            slots |= 1U << node->data_slot;
        } else if (node->length || node->data_slot) return -1;
        for (uint32_t j = 0; j < i; j++) {
            if (image->nodes[j].kind && image->nodes[j].parent == node->parent
                && !strcmp(image->nodes[j].name, node->name)) return -1;
        }
        uint32_t parent = node->parent;
        for (uint32_t depth = 0; ; depth++) {
            if (depth >= FSD_TREE_NODES) return -1;
            if (parent < FSD_TREE_NODE_BASE) {
                if (!tree->io.directory(tree->io.context, parent)) return -1;
                break;
            }
            uint32_t index = parent - FSD_TREE_NODE_BASE;
            if (index >= FSD_TREE_NODES || index == i || image->nodes[index].kind != TREE_DIRECTORY) return -1;
            parent = image->nodes[index].parent;
        }
    }
    return 0;
}

static int transfer(FsdTree* tree, int write, uint64_t sector, uint32_t count, void* bytes) {
    return tree->io.transfer(tree->io.context, write, sector, count, bytes);
}

static int finish(FsdTree* tree, FsdTreeImage* image) {
    TreeCommit clear = {0};
    return transfer(tree, 1, FSD_TREE_HOME_SECTOR, FSD_TREE_SECTORS, image)
        || tree->io.flush(tree->io.context)
        || transfer(tree, 1, FSD_TREE_HEADER_SECTOR, 1, &clear)
        || tree->io.flush(tree->io.context) ? -1 : 0;
}

int fsd_tree_load(FsdTree* tree) {
    TreeCommit header;
    if (transfer(tree, 0, FSD_TREE_HEADER_SECTOR, 1, &header)
        || transfer(tree, 0, FSD_TREE_HOME_SECTOR, FSD_TREE_SECTORS, &tree->current)) goto fail;
    int fresh = zero(&tree->current, sizeof(tree->current));
    int home_valid = !fresh && tree->current.magic == FSD_TREE_MAGIC
        && tree->current.generation && tree->current.checksum == fsd_tree_checksum(&tree->current)
        && fsd_tree_validate(tree, &tree->current) == 0;
    if (!zero(&header, sizeof(header))) {
        uint32_t checksum = header.checksum;
        header.checksum = 0;
        if (header.magic != FSD_TREE_COMMIT_MAGIC || !header.generation
            || checksum != crc32(&header, sizeof(header))
            || !zero(header.reserved, sizeof(header.reserved))
            || transfer(tree, 0, FSD_TREE_PAYLOAD_SECTOR, FSD_TREE_SECTORS, &tree->next)
            || tree->next.magic != FSD_TREE_MAGIC || tree->next.generation != header.generation
            || tree->next.checksum != header.payload_checksum
            || tree->next.checksum != fsd_tree_checksum(&tree->next)
            || fsd_tree_validate(tree, &tree->next)
            || (home_valid && header.generation < tree->current.generation)
            || finish(tree, &tree->next)) goto fail;
        tree->current = tree->next;
    } else if (!fresh && !home_valid) goto fail;
    tree->enabled = 1;
    return 0;
fail:
    tree->failed = 1;
    return -1;
}

int fsd_tree_commit(FsdTree* tree) {
    if (!tree->enabled || tree->failed || tree->current.generation == UINT32_MAX
        || fsd_tree_validate(tree, &tree->next)) return -1;
    tree->next.magic = FSD_TREE_MAGIC;
    tree->next.generation = tree->current.generation + 1U;
    tree->next.checksum = fsd_tree_checksum(&tree->next);
    TreeCommit header = {.magic = FSD_TREE_COMMIT_MAGIC, .generation = tree->next.generation,
                          .payload_checksum = tree->next.checksum};
    header.checksum = crc32(&header, sizeof(header));
    if (transfer(tree, 1, FSD_TREE_PAYLOAD_SECTOR, FSD_TREE_SECTORS, &tree->next)
        || tree->io.flush(tree->io.context)
        || transfer(tree, 1, FSD_TREE_HEADER_SECTOR, 1, &header)
        || tree->io.flush(tree->io.context) || finish(tree, &tree->next)) {
        // An I/O failure can have an uncertain durable outcome. Reject further
        // mutations until replay; never continue from an uncommitted RAM view.
        tree->failed = 1;
        return -1;
    }
    tree->current = tree->next;
    return 0;
}
