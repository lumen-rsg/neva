#pragma once
#include <stddef.h>
#include <stdint.h>

#define FSD_TREE_NODES 16U
#define FSD_TREE_FILES 8U
#define FSD_TREE_FILE_BYTES 8192U
#define FSD_TREE_NODE_BASE 208U
#define FSD_TREE_HEADER_SECTOR 64U
#define FSD_TREE_PAYLOAD_SECTOR 65U
#define FSD_TREE_MAGIC 0x31525457U
#define FSD_TREE_COMMIT_MAGIC 0x31435457U

typedef struct {
    uint32_t generation;
    uint16_t parent;
    uint8_t kind;
    uint8_t data_slot;
    uint16_t length;
    uint16_t mode;
    char name[32];
    uint8_t reserved[20];
} FsdTreeNode;

typedef struct {
    uint32_t magic;
    uint32_t generation;
    uint32_t checksum;
    uint8_t reserved[500];
    FsdTreeNode nodes[FSD_TREE_NODES];
    uint8_t data[FSD_TREE_FILES][FSD_TREE_FILE_BYTES];
} FsdTreeImage;
#define FSD_TREE_SECTORS (sizeof(FsdTreeImage) / 512U)
#define FSD_TREE_HOME_SECTOR (FSD_TREE_PAYLOAD_SECTOR + FSD_TREE_SECTORS)
#define FSD_TREE_END_SECTOR (FSD_TREE_HOME_SECTOR + FSD_TREE_SECTORS)

typedef struct {
    void* context;
    int (*transfer)(void* context, int write, uint64_t sector, uint32_t count, void* bytes);
    int (*flush)(void* context);
    int (*directory)(void* context, uint32_t node);
} FsdTreeIo;

typedef struct {
    FsdTreeIo io;
    FsdTreeImage current;
    FsdTreeImage next;
    uint8_t failed;
    uint8_t enabled;
} FsdTree;

int fsd_tree_load(FsdTree* tree);
int fsd_tree_commit(FsdTree* tree);
int fsd_tree_validate(const FsdTree* tree, const FsdTreeImage* image);
uint32_t fsd_tree_checksum(FsdTreeImage* image);
