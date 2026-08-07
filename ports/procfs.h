#pragma once

#include "vfs.h"

IVfs* procfs_init(void);
int   procfs_add(IVfs* procfs, const char* name, uint32_t type);
