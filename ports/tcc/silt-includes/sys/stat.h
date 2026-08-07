#pragma once
#include <stdint.h>

#define S_IFMT  0170000
#define S_IFDIR 0040000
#define S_IFREG 0100000

struct stat {
    uint32_t st_mode;
    uint32_t st_uid;
    uint32_t st_gid;
    uint64_t st_size;
};

int stat(const char *path, struct stat *buf);
int fstat(int fd, struct stat *buf);
int mkdir(const char *path, unsigned mode);
